import sys
import unittest

E = sys.monitoring.events
TOOL_ID = 3


class _MonitorHelper:
    def __init__(self, target_name):
        self.target_name = target_name
        self.events = []

    def __enter__(self):
        sys.monitoring.use_tool_id(TOOL_ID, "iter49a")
        sys.monitoring.register_callback(TOOL_ID, E.LINE, self._on_line)
        sys.monitoring.register_callback(TOOL_ID, E.BRANCH_LEFT, self._on_bl)
        sys.monitoring.register_callback(TOOL_ID, E.BRANCH_RIGHT, self._on_br)
        return self

    def __exit__(self, *exc):
        sys.monitoring.set_events(TOOL_ID, 0)
        sys.monitoring.register_callback(TOOL_ID, E.LINE, None)
        sys.monitoring.register_callback(TOOL_ID, E.BRANCH_LEFT, None)
        sys.monitoring.register_callback(TOOL_ID, E.BRANCH_RIGHT, None)
        sys.monitoring.free_tool_id(TOOL_ID)

    def _on_line(self, code, line):
        if code.co_name == self.target_name:
            self.events.append(("L", line - code.co_firstlineno))

    def _on_bl(self, code, offset, dest):
        if code.co_name == self.target_name:
            self.events.append("BL")

    def _on_br(self, code, offset, dest):
        if code.co_name == self.target_name:
            self.events.append("BR")


class ObserverFenceIter49ATests(unittest.TestCase):
    def test_bug1a_retire_close_arms_monitoring(self):
        with _MonitorHelper("f") as mon:
            class T:
                def __del__(self):
                    sys.monitoring.set_events(TOOL_ID, E.LINE | E.BRANCH_LEFT)
                    mon.events.append("ARM")

            def f():
                T()
                y = 1
                if y:
                    y += 1
                return y

            self.assertEqual(f(), 2)
            self.assertEqual(
                mon.events,
                ["ARM", ("L", 2), ("L", 3), "BL", ("L", 4), ("L", 5)],
            )

    def test_bug1b_super_attr_explicit_retire_sources(self):
        with _MonitorHelper("f") as mon:
            class T:
                def __del__(self):
                    sys.monitoring.set_events(TOOL_ID, E.LINE | E.BRANCH_LEFT)
                    mon.events.append("ARM")

            class Base:
                x = 1

                def m(self):
                    return 1

            class Sub(Base):
                def __init__(self, t):
                    self.t = t

            def f():
                v = super(Sub, Sub(T())).x
                if v:
                    v += 1
                return v

            self.assertEqual(f(), 2)
            self.assertEqual(
                mon.events,
                ["ARM", ("L", 2), "BL", ("L", 3), ("L", 4)],
            )

    def test_bug1b_super_method_explicit_retire_sources(self):
        with _MonitorHelper("f") as mon:
            class T:
                def __del__(self):
                    sys.monitoring.set_events(TOOL_ID, E.LINE | E.BRANCH_LEFT)
                    mon.events.append("ARM")

            class Base:
                def m(self):
                    return 1

            class Sub(Base):
                def __init__(self, t):
                    self.t = t

            def f():
                v = super(Sub, Sub(T())).m()
                if v:
                    v += 1
                return v

            self.assertEqual(f(), 2)
            self.assertEqual(
                mon.events,
                ["ARM", ("L", 2), "BL", ("L", 3), ("L", 4)],
            )

    def test_bug1c_pattern_class_retire_sources(self):
        with _MonitorHelper("f") as mon:
            class T:
                def __del__(self):
                    sys.monitoring.set_events(TOOL_ID, E.LINE | E.BRANCH_LEFT)
                    mon.events.append("ARM")

            class P:
                __match_args__ = ("v",)

                def __init__(self, v, t):
                    self.v = v
                    self.t = t

            def f():
                match P(1, T()):
                    case P(x):
                        y = x + 1
                return y

            self.assertEqual(f(), 2)
            self.assertEqual(
                mon.events,
                ["ARM", "BL", ("L", 3), ("L", 4)],
            )

    def test_bug1d_template_interpolation_retire_sources(self):
        with _MonitorHelper("f") as mon:
            class S(str):
                def __del__(self):
                    sys.monitoring.set_events(TOOL_ID, E.LINE | E.BRANCH_LEFT)
                    mon.events.append("ARM")

            def f():
                tpl = t"{1:{S()}}"
                y = len(tpl.interpolations)
                if y:
                    y += 1
                return y

            self.assertEqual(f(), 2)
            self.assertEqual(
                mon.events,
                ["ARM", ("L", 2), ("L", 3), "BL", ("L", 4), ("L", 5)],
            )

    def test_bug1e_unpack_publish_items_displaced_local(self):
        with _MonitorHelper("f") as mon:
            class T:
                def __del__(self):
                    sys.monitoring.set_events(TOOL_ID, E.LINE | E.BRANCH_LEFT)
                    mon.events.append("ARM")

            def f(pair):
                a = T()
                b = 0
                a, b = pair
                if a:
                    b += a
                return b

            self.assertEqual(f((1, 2)), 3)
            self.assertEqual(
                mon.events,
                ["ARM", ("L", 4), "BL", ("L", 5), ("L", 6)],
            )

    def test_bug2_foriter_licm_cache_and_deferred_close_block_end(self):
        cnt = [0]
        log = []

        class T:
            def __init__(self, k):
                self.k = k

            def __del__(self):
                if self.k == 7:
                    sys.monitoring.set_events(TOOL_ID, E.LINE)
                if self.k == 43:
                    sys.monitoring.set_events(TOOL_ID, 0)

        def run(n):
            t = 0
            for x, y in zip([T(j) for j in range(n)], tuple(range(n))): t += x.k - y
            for i, v in enumerate((T(j), j) for j in range(n)): t += v[1] + i
            for p in map(lambda j: (T(j), j * 2), range(n)):
                t += p[1]
                log.append(len(log) & 1)
            return t

        sys.monitoring.use_tool_id(TOOL_ID, "iter49a_b2")
        sys.monitoring.register_callback(
            TOOL_ID,
            E.LINE,
            lambda c, l: cnt.__setitem__(0, cnt[0] + 1)
            if c.co_name == "run" else None,
        )
        try:
            run(50)
        finally:
            sys.monitoring.set_events(TOOL_ID, 0)
            sys.monitoring.register_callback(TOOL_ID, E.LINE, None)
            sys.monitoring.free_tool_id(TOOL_ID)
        self.assertEqual(cnt[0], 109)

    def test_bug2b_fused_compare_across_closes_eflags_safety(self):
        # Exercises predicate fusion across multiple own.Close ops where
        # destructors toggle monitoring mid-loop (Astra defensive hardening).
        events = []

        class Box:
            def __init__(self, v, arm=False, disarm=False):
                self.v = v
                self.arm = arm
                self.disarm = disarm

            def __del__(self):
                if self.arm:
                    sys.monitoring.set_events(TOOL_ID, E.LINE)
                elif self.disarm:
                    sys.monitoring.set_events(TOOL_ID, 0)

        def f(n):
            acc = 0
            a = Box(0)
            b = Box(0)
            for i in range(n):
                cond = (i & 1) == 0
                a = Box(i, arm=(i == 10), disarm=(i == 20))
                b = Box(i + 1)
                if cond:
                    acc += a.v
                else:
                    acc += b.v
            return acc

        sys.monitoring.use_tool_id(TOOL_ID, "iter49a_eflags")
        sys.monitoring.register_callback(
            TOOL_ID,
            E.LINE,
            lambda c, l: events.append(l - c.co_firstlineno)
            if c.co_name == "f" else None,
        )
        try:
            res = f(30)
        finally:
            sys.monitoring.set_events(TOOL_ID, 0)
            sys.monitoring.register_callback(TOOL_ID, E.LINE, None)
            sys.monitoring.free_tool_id(TOOL_ID)
        expected_acc = sum(i if (i & 1) == 0 else i + 1 for i in range(30))
        self.assertEqual(res, expected_acc)
        # Lines after a/b reassignment in iteration 11 must be observed
        self.assertGreater(len(events), 20)

    def test_bug3_foriter_exhaust_tp_iternext_branch_right(self):
        with _MonitorHelper("f") as mon:
            class T:
                def __init__(self, k):
                    self.k = k

                def __del__(self):
                    if self.k == 2:
                        sys.monitoring.set_events(TOOL_ID, E.LINE | E.BRANCH_RIGHT)
                        mon.events.append("ARM")

            def f():
                t = 0
                for x, _ in zip([T(j) for j in range(5)], range(5)):
                    t += x.k
                return t

            self.assertEqual(f(), 10)
            self.assertEqual(mon.events, ["ARM", "BR", ("L", 4)])

    def test_bug3b_foriter_exhaust_local_held_iter_branch_right(self):
        # Same exhaustion arming when the zip iterator has refcount > 1
        # (held in a local variable so own.Close does not deallocate it).
        with _MonitorHelper("f") as mon:
            class T:
                def __init__(self, k):
                    self.k = k

                def __del__(self):
                    if self.k == 2:
                        sys.monitoring.set_events(TOOL_ID, E.LINE | E.BRANCH_RIGHT)
                        mon.events.append("ARM")

            def f():
                t = 0
                it = zip([T(j) for j in range(5)], range(5))
                for x, _ in it:
                    t += x.k
                return t

            self.assertEqual(f(), 10)
            self.assertEqual(mon.events, ["ARM", "BR", ("L", 5)])

    def test_bug3c_foriter_item_arm_does_not_fire_spurious_branch_left(self):
        with _MonitorHelper("f") as mon:
            class Iter:
                def __init__(self):
                    self.i = 0

                def __iter__(self):
                    return self

                def __next__(self):
                    self.i += 1
                    if self.i == 2:
                        sys.monitoring.set_events(
                            TOOL_ID, E.LINE | E.BRANCH_LEFT | E.BRANCH_RIGHT
                        )
                        mon.events.append("ARM")
                    if self.i > 2:
                        raise StopIteration
                    return self.i

            def f():
                t = 0
                for x in Iter():
                    t += x
                return t

            self.assertEqual(f(), 3)
            self.assertEqual(
                mon.events,
                ["ARM", ("L", 3), ("L", 2), "BR", ("L", 4)],
            )

    def test_bug3d_foriter_gen_retval_del_branch_right(self):
        with _MonitorHelper("f") as mon:
            class T:
                def __del__(self):
                    sys.monitoring.set_events(TOOL_ID, E.LINE | E.BRANCH_RIGHT)
                    mon.events.append("ARM")

            def g():
                yield 1
                return T()

            def f():
                t = 0
                for x in g():
                    t += x
                return t

            self.assertEqual(f(), 1)
            self.assertEqual(mon.events, ["ARM", "BR", ("L", 4)])


if __name__ == "__main__":
    unittest.main()
