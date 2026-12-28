"""Regression tests for Round-61 Track 117A fixes:

1. Whole-backend int32_t displacement overflow in obj.AsciiCharAt and
   obj.ListPlaceItem (x86_64/lower.c, aarch64/lower.c), plus method-JIT
   tramp_raise_word / LICM buffer-lease defensive guards (Opus Bug 5).
2. Python/instrumentation.c legacy BRANCH wrapper and monitoring callable UAF
   when a callback unregisters itself mid-dispatch (Opus Bug 4).
3. except* single inline-scalar / non-exception remainder from custom
   ExceptionGroup.split() reaching Reraise / ExceptEnter / ExceptMatch /
   ExceptLeave / WithExit (Neon Bug 1).
"""

import gc
import os
import sys
import unittest


def _available_ram_gib():
    try:
        with open("/proc/meminfo", "r", encoding="ascii") as f:
            for line in f:
                if line.startswith("MemAvailable:"):
                    kb = int(line.split()[1])
                    return kb / (1024 * 1024)
    except OSError:
        pass
    return 0.0


class TestJitConstIndexDisplacementOverflow(unittest.TestCase):
    """Opus Bug 5: int32_t displacement overflow in obj.AsciiCharAt / ListPlaceItem."""

    @unittest.skipIf(_available_ram_gib() < 4.0, "requires >= 4 GiB available RAM")
    def test_ascii_char_at_disp_overflow_boundary(self):
        # sizeof(PyASCIIObject) is 40-48 bytes; indexing near INT32_MAX wraps
        # (int32_t)sizeof(PyASCIIObject) + imm negative if unguarded.
        s = "a" * (2**31 - 1) + "bc"
        self.assertEqual(len(s), 2**31 + 1)

        def read_max_i32(text, n):
            ok = 0
            for _ in range(n):
                if text[2147483647] == "b":
                    ok += 1
            return ok

        def read_near_boundary(text, n):
            ok = 0
            for _ in range(n):
                if (text[2147483600] == "a"
                        and text[2147483646] == "a"
                        and text[2147483647] == "b"
                        and text[2147483648] == "c"):
                    ok += 1
            return ok

        n = 2000
        self.assertEqual(read_max_i32(s, n), n)
        self.assertEqual(read_near_boundary(s, n), n)

    def test_ascii_char_at_various_const_and_dynamic_indices(self):
        s = "0123456789" * 7000 + "Z"

        def f(text, n):
            ok = 0
            for i in range(n):
                if (text[0] == "0"
                        and text[9] == "9"
                        and text[4096] == "6"
                        and text[65536] == "6"
                        and text[70000] == "Z"
                        and text[-1] == "Z"
                        and text[i % 10] == str(i % 10)):
                    ok += 1
            return ok

        self.assertEqual(f(s, 1000), 1000)

    def test_list_place_and_const_index_hot_loop(self):
        def build_and_check(n):
            total = 0
            for i in range(n):
                xs = [i, i + 1, i + 2, i + 3, i + 4, i + 5, i + 6, i + 7]
                total += xs[0] + xs[7]
            return total

        expected = sum(2 * i + 7 for i in range(1000))
        self.assertEqual(build_and_check(1000), expected)


class TestMonitoringCallbackSelfUnregisterUAF(unittest.TestCase):
    """Opus Bug 4: self-unregistering monitoring callbacks must not UAF."""

    def _free_tools(self, tools):
        M = sys.monitoring
        for tid in tools:
            try:
                M.free_tool_id(tid)
            except ValueError:
                pass

    def test_legacy_branch_right_self_unregister_no_uaf(self):
        M = sys.monitoring
        E = M.events
        gc_was_enabled = gc.isenabled()
        gc.disable()
        try:
            M.use_tool_id(5, "iter117_a")
            M.use_tool_id(0, "iter117_victim")
            keep = []
            seen = []

            def cb(code, src, dst):
                # Drops the last reference to the running _PyLegacyBranchEventHandler
                M.register_callback(5, E.BRANCH, None)
                # Reclaim the freed wrapper slot with zeroed bytes so a UAF
                # read of self->tool_id would read 0 and strip tool 0's event.
                keep.extend(bytes(bytearray(15)) for _ in range(200))
                return M.DISABLE

            def f(x):
                if x:
                    return 1
                return 2

            M.register_callback(5, E.BRANCH, cb)
            M.register_callback(0, E.BRANCH_RIGHT, lambda *a: seen.append(a[1:]))
            M.set_local_events(5, f.__code__, E.BRANCH)
            M.set_local_events(0, f.__code__, E.BRANCH_RIGHT)

            self.assertEqual(f(True), 1)
            self.assertEqual(f(False), 2)
            self.assertEqual(len(seen), 1, f"UAF stripped victim tool 0 event: {seen!r}")
        finally:
            self._free_tools((5, 0))
            if gc_was_enabled:
                gc.enable()

    def test_legacy_branch_left_self_unregister_no_uaf(self):
        M = sys.monitoring
        E = M.events
        gc_was_enabled = gc.isenabled()
        gc.disable()
        try:
            M.use_tool_id(5, "iter117_a")
            M.use_tool_id(0, "iter117_victim")
            keep = []
            seen = []

            def cb(code, src, dst):
                M.register_callback(5, E.BRANCH, None)
                keep.extend(bytes(bytearray(15)) for _ in range(200))
                return M.DISABLE

            def f(x):
                if x:
                    return 1
                return 2

            M.register_callback(5, E.BRANCH, cb)
            M.register_callback(0, E.BRANCH_LEFT, lambda *a: seen.append(a[1:]))
            M.set_local_events(5, f.__code__, E.BRANCH)
            M.set_local_events(0, f.__code__, E.BRANCH_LEFT)

            self.assertEqual(f(False), 2)
            self.assertEqual(f(True), 1)
            self.assertEqual(len(seen), 1, f"UAF stripped victim tool 0 event: {seen!r}")
        finally:
            self._free_tools((5, 0))
            if gc_was_enabled:
                gc.enable()

    def test_legacy_branch_clears_local_events_and_returns_disable(self):
        M = sys.monitoring
        E = M.events
        try:
            M.use_tool_id(5, "iter117_clear")

            def f(x):
                if x:
                    return 1
                return 2

            def cb(code, src, dst):
                M.set_local_events(5, code, 0)
                M.register_callback(5, E.BRANCH, None)
                return M.DISABLE

            M.register_callback(5, E.BRANCH, cb)
            M.set_local_events(5, f.__code__, E.BRANCH)
            self.assertEqual(f(True), 1)
            self.assertEqual(f(False), 2)
        finally:
            self._free_tools((5,))

    def test_custom_callable_self_unregister_kept_alive_across_call(self):
        M = sys.monitoring
        E = M.events
        events_log = []
        keep = []

        class SelfUnregisteringCallable:
            def __init__(self, marker):
                self.marker = marker

            def __call__(self, code, offset):
                M.register_callback(5, E.PY_START, None)
                keep.extend(bytes(bytearray(32)) for _ in range(200))
                events_log.append(("call", self.marker))
                return M.DISABLE

            def __del__(self):
                events_log.append(("del", self.marker))

        def target():
            return 42

        try:
            M.use_tool_id(5, "iter117_callable")
            M.register_callback(5, E.PY_START, SelfUnregisteringCallable("ok"))
            M.set_local_events(5, target.__code__, E.PY_START)
            self.assertEqual(target(), 42)
            gc.collect()
            self.assertEqual(events_log, [("call", "ok"), ("del", "ok")])
        finally:
            self._free_tools((5,))


class TestExceptStarNonExceptionRemainderReraise(unittest.TestCase):
    """Neon Bug 1: single inline-scalar / non-exception split() remainder."""

    def _run_bare_except(self, remainder, iters=300):
        class EG(ExceptionGroup):
            def split(self, typ):
                return ValueError("match"), remainder

        def f():
            try:
                try:
                    raise EG("x", [ValueError(1), TypeError(2)])
                except* ValueError:
                    pass
                except* TypeError:
                    pass
            except:
                return "caught"
            return "no_exc"

        results = [f() for _ in range(iters)]
        return results

    def test_inline_int_remainders(self):
        for val in (5, 0, -5, 42, 1000, -100000, 10**12, 10**40):
            with self.subTest(val=val):
                res = self._run_bare_except(val, iters=50)
                self.assertTrue(all(r == "caught" for r in res))

    def test_inline_float_remainders(self):
        for val in (1.5, 0.0, -3.25, float("inf"), float("nan")):
            with self.subTest(val=val):
                res = self._run_bare_except(val, iters=50)
                self.assertTrue(all(r == "caught" for r in res))

    def test_non_exception_object_remainders(self):
        for val in ("not_an_exc", True, False, (1, 2), object()):
            with self.subTest(val=val):
                res = self._run_bare_except(val, iters=50)
                self.assertTrue(all(r == "caught" for r in res))

    def test_none_remainder_does_not_raise(self):
        res = self._run_bare_except(None, iters=50)
        self.assertTrue(all(r == "no_exc" for r in res))

    def test_typed_except_does_not_match_non_exception_remainder(self):
        for val in (5, 1.5, 1000, "not_an_exc"):
            with self.subTest(val=val):
                class EG(ExceptionGroup):
                    def split(self, typ):
                        return ValueError("match"), val

                def f():
                    try:
                        try:
                            raise EG("x", [ValueError(1), TypeError(2)])
                        except* ValueError:
                            pass
                        except* TypeError:
                            pass
                    except ValueError:
                        return "value_error"
                    except BaseException:
                        return "base_exception"
                    except:
                        return "bare"

                for _ in range(50):
                    self.assertEqual(f(), "bare")

    def test_context_manager_with_non_exception_remainder(self):
        for val in (5, 1.5, "not_an_exc"):
            with self.subTest(val=val):
                seen = []

                class CM:
                    def __enter__(self):
                        return self

                    def __exit__(self, tp, exc, tb):
                        seen.append((tp, exc, tb))
                        return True

                class EG(ExceptionGroup):
                    def split(self, typ):
                        return ValueError("match"), val

                def f():
                    with CM():
                        try:
                            raise EG("x", [ValueError(1), TypeError(2)])
                        except* ValueError:
                            pass
                        except* TypeError:
                            pass
                    return "suppressed"

                for _ in range(30):
                    self.assertEqual(f(), "suppressed")
                self.assertEqual(len(seen), 30)
                self.assertEqual(seen[-1][0], type(val))
                self.assertEqual(seen[-1][1], val)
                self.assertIsNone(seen[-1][2])

    def test_reraise_origin_via_finally_in_except_star(self):
        for val in (5, 1.5, "not_an_exc"):
            with self.subTest(val=val):
                class EG(ExceptionGroup):
                    def split(self, typ):
                        return ValueError("match"), val

                log = []

                def f():
                    try:
                        try:
                            try:
                                raise EG("x", [ValueError(1), TypeError(2)])
                            except* ValueError:
                                pass
                            except* TypeError:
                                pass
                        finally:
                            log.append("fin")
                    except:
                        return "caught"

                for _ in range(30):
                    self.assertEqual(f(), "caught")
                self.assertEqual(len(log), 30)

    def test_r60_multi_exception_with_non_exception_rest_still_value_error(self):
        for val in (5, 1.5, "not_an_exc"):
            with self.subTest(val=val):
                class EG(ExceptionGroup):
                    def split(self, typ):
                        return ValueError("match"), val

                with self.assertRaisesRegex(
                    ValueError,
                    r"Item 1 of second argument \(exceptions\) is not an exception",
                ):
                    try:
                        raise EG("x", [ValueError(1), TypeError(2)])
                    except* ValueError:
                        raise KeyError("from handler")
                    except* TypeError:
                        pass


if __name__ == "__main__":
    unittest.main()
