"""Regression tests for Round-71 Opus Bug 5 and JIT/monitoring hardening (Iter 127C)."""

import os
import subprocess
import sys
import textwrap
import unittest


def _run_python(code, *, extra_env=None):
    env = os.environ.copy()
    if extra_env:
        env.update(extra_env)
    cmd = [sys.executable, "-P", "-W", "ignore::DeprecationWarning", "-c", code]
    return subprocess.run(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=30,
        env=env,
    )


class StoreElimDelOrderTests(unittest.TestCase):
    """Opus R71 Bug 5: StoreElim must not fold STORE_FAST across local reads."""

    def test_store_elim_call_producer_preserves_local_read_before_del(self):
        class D:
            def __init__(self, frame):
                self.frame = frame

            def __del__(self):
                self.frame.f_locals["y"] = "new"

        class O:
            pass

        def f():
            return 1

        def g(n):
            s = 0
            for i in range(n):
                s += i
            o = O()
            y = "old"
            x = D(sys._getframe())
            x, o.a = f(), y
            return o.a, y

        for _ in range(150):
            a_val, y_val = g(60)
            self.assertEqual(a_val, "old")
            self.assertEqual(y_val, "new")

    def test_store_elim_all_producers_preserve_local_read_before_del(self):
        class D:
            def __init__(self, frame):
                self.frame = frame

            def __del__(self):
                self.frame.f_locals["y"] = "new"

        class O:
            pass

        def prod_call(a, b, lst, src):
            o = O()
            y = "old"
            x = D(sys._getframe())
            x, o.a = abs(-1), y
            return o.a, y

        def prod_getitem(a, b, lst, src):
            o = O()
            y = "old"
            x = D(sys._getframe())
            x, o.a = lst[0], y
            return o.a, y

        def prod_add(a, b, lst, src):
            o = O()
            y = "old"
            x = D(sys._getframe())
            x, o.a = a + b, y
            return o.a, y

        def prod_tuple(a, b, lst, src):
            o = O()
            y = "old"
            x = D(sys._getframe())
            x, o.a = (1, 2), y
            return o.a, y

        def prod_getattr(a, b, lst, src):
            o = O()
            y = "old"
            x = D(sys._getframe())
            x, o.a = src.v, y
            return o.a, y

        def prod_two_locals(a, b, lst, src):
            y = "old"
            x = D(sys._getframe())
            x, z = a + b, y
            return z, y

        src = O()
        src.v = 42
        lst = [99]
        for fn in (
            prod_call,
            prod_getitem,
            prod_add,
            prod_tuple,
            prod_getattr,
            prod_two_locals,
        ):
            for _ in range(150):
                first, second = fn(3, 4, lst, src)
                self.assertEqual(first, "old", msg=fn.__name__)
                self.assertEqual(second, "new", msg=fn.__name__)

    def test_store_elim_cell_read_not_reordered_across_del(self):
        class D:
            def __init__(self, setter):
                self.setter = setter

            def __del__(self):
                self.setter("new")

        class O:
            pass

        def f():
            return 1

        def g():
            y = "old"

            def set_y(v):
                nonlocal y
                y = v

            o = O()
            x = D(set_y)
            x, o.a = f(), y
            return o.a, y

        for _ in range(150):
            a_val, y_val = g()
            self.assertEqual(a_val, "old")
            self.assertEqual(y_val, "new")

    def test_store_elim_const_intervening_still_works(self):
        deaths = []

        class D:
            def __del__(self):
                deaths.append("dead")

        def f():
            return 7

        def g():
            x = D()
            x, y = f(), 99
            return x, y

        for _ in range(50):
            self.assertEqual(g(), (7, 99))
        self.assertEqual(len(deaths), 50)

    def test_store_elim_bug5_modes_subprocess(self):
        script = textwrap.dedent("""
            import sys

            class D:
                def __init__(self, frame):
                    self.frame = frame
                def __del__(self):
                    self.frame.f_locals['y'] = 'new'

            class O:
                pass

            def f():
                return 1

            def g(n):
                s = 0
                for i in range(n):
                    s += i
                o = O()
                y = 'old'
                x = D(sys._getframe())
                x, o.a = f(), y
                return o.a

            seen = set()
            for _ in range(100):
                seen.add(g(50))
            assert seen == {'old'}, f"unexpected {seen!r}"
            print("OK")
        """)
        modes = [
            {"PYTHON_JIT": "off", "PYTHON_TRACE": "off"},
            {"PYTHON_JIT": "on", "PYTHON_TRACE": "on"},
            {"PYTHON_JIT": "always", "PYTHON_TRACE": "off"},
            {"PYTHON_JIT": "on", "PYTHON_TRACE": "always"},
            {"PYTHON_JIT": "on", "PYTHON_TRACE": "deopt"},
        ]
        for extra_env in modes:
            proc = _run_python(script, extra_env=extra_env)
            self.assertEqual(
                proc.returncode,
                0,
                f"env={extra_env} rc={proc.returncode} stderr={proc.stderr!r}",
            )
            self.assertEqual(proc.stdout.strip(), "OK", f"env={extra_env}")


class LegacyBranchDisableTests(unittest.TestCase):
    """Hardening tests for legacy sys.monitoring.events.BRANCH + DISABLE."""

    def _find_free_tool_id(self):
        m = sys.monitoring
        for tid in range(6):
            if m.get_tool(tid) is None:
                return tid
        self.skipTest("no free sys.monitoring tool id")

    def test_legacy_branch_disable_silences_both_arms_and_restarts(self):
        m = sys.monitoring
        E = m.events
        tid = self._find_free_tool_id()
        seen = []

        def cb(code, src, dst):
            seen.append((src, dst))
            return m.DISABLE

        def f(x):
            if x:
                return 1
            return 2

        m.use_tool_id(tid, "iter127c_branch_disable")
        try:
            m.register_callback(tid, E.BRANCH, cb)
            m.set_local_events(tid, f.__code__, E.BRANCH)
            self.assertEqual(f(True), 1)
            self.assertEqual(f(False), 2)
            self.assertEqual(len(seen), 1)

            m.restart_events()
            self.assertEqual(f(False), 2)
            self.assertEqual(f(True), 1)
            self.assertEqual(len(seen), 2)
        finally:
            m.set_local_events(tid, f.__code__, 0)
            m.register_callback(tid, E.BRANCH, None)
            m.free_tool_id(tid)

    def test_legacy_branch_self_unregister_then_disable(self):
        m = sys.monitoring
        E = m.events
        tid = self._find_free_tool_id()
        seen = []

        def f(x):
            if x:
                return 1
            return 2

        def cb(code, src, dst):
            seen.append((src, dst))
            m.set_local_events(tid, code, 0)
            m.register_callback(tid, E.BRANCH, None)
            return m.DISABLE

        m.use_tool_id(tid, "iter127c_branch_self_unreg")
        try:
            m.register_callback(tid, E.BRANCH, cb)
            m.set_local_events(tid, f.__code__, E.BRANCH)
            self.assertEqual(f(True), 1)
            self.assertEqual(f(False), 2)
            self.assertEqual(len(seen), 1)
        finally:
            m.set_local_events(tid, f.__code__, 0)
            m.register_callback(tid, E.BRANCH, None)
            m.free_tool_id(tid)

    def test_legacy_branch_for_iter_disable(self):
        m = sys.monitoring
        E = m.events
        tid = self._find_free_tool_id()
        seen = []

        def cb(code, src, dst):
            seen.append((src, dst))
            return m.DISABLE

        def loop(xs):
            total = 0
            for x in xs:
                total += x
            return total

        m.use_tool_id(tid, "iter127c_branch_for_iter")
        try:
            m.register_callback(tid, E.BRANCH, cb)
            m.set_local_events(tid, loop.__code__, E.BRANCH)
            self.assertEqual(loop([1, 2, 3]), 6)
            self.assertEqual(loop([]), 0)
            self.assertEqual(len(seen), 1)
        finally:
            m.set_local_events(tid, loop.__code__, 0)
            m.register_callback(tid, E.BRANCH, None)
            m.free_tool_id(tid)


if __name__ == "__main__":
    unittest.main()
