"""Regression tests for Iter 124 Track 124A (Round-68 pystate, warnings,
trace recorder, and sys.monitoring fixes).

Covers all 8 Round-68 reproducers fixed by Track 124A:
1. Opus Bug 1a / 1b & Neon R68-N02a (CRITICAL — Python/pystate.c):
   audit_hooks and sys.monitoring callback finalizers drain BEFORE
   _PyCodec_Fini(interp), so codecs.lookup(...) succeeds during shutdown.
2. Neon R68-N02b (CRITICAL — Python/pystate.c):
   at-fork / audit / monitoring finalizers drain BEFORE _PyAST_Fini(interp),
   so compile(...) succeeds during shutdown.
3. Neon R68-N02c (HIGH — Python/pystate.c):
   PyDict_Clear(interp->sysdict) drains finalizers BEFORE
   PyDict_Clear(interp->builtins) and Py_CLEAR(interp->sysdict/builtins),
   so sys.__dict__ finalizers still see populated builtins.__dict__.
4. Opus Bug 2 (CRITICAL — Python/_warnings.c):
   _PyWarnings_Fini() drains queued finalizers after clearing st->filters,
   st->once_registry, and st->default_action BEFORE clearing st->context, and
   get_warnings_context() guards st->context == NULL during late shutdown,
   preventing SIGSEGV when _warnings.warn() runs from a warnings finalizer.
5. Opus Bug 4 (MEDIUM — Python/jit/trace/record.c):
   end_recording() releases strong references to recorded code objects in
   rec->log.codes so dead code objects are collected immediately by GC, while
   keeping _PyTrace_LastLog() safe against freed code objects.
6. Opus Bug 5 (LOW — Python/instrumentation.c):
   pending_call_disable_take() re-checks !code->_co_monitoring->multitools
   before applying pending single-tool disables, preventing spurious
   C_RETURN / C_RAISE delivery when a second tool is enabled during a C call.
7. Opus Bug 6 (LOW — Python/instrumentation.c):
   call_one_instrument() (and branch_handler_vectorcall()) drops and drains
   a self-unregistering monitoring callback while tstate->tracing > 0 so its
   __del__ is not spuriously monitored.
"""

import gc
import os
import sys
import unittest
import weakref
from test.support import script_helper

try:
    import _testcapi
except ImportError:
    _testcapi = None

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None


class TestR68PystateShutdownDrainBarriers(unittest.TestCase):
    def test_bug1a_audit_hook_del_codec_lookup(self):
        code = r"""
import sys, os, codecs

codecs.lookup("cp1252")
ns = {"__name__": "late", "lookup": codecs.lookup, "write": os.write}
exec('''
class Hook:
    def __call__(self, event, args):
        pass
    def __del__(self, lookup=lookup, write=write):
        lookup("cp1252")
        write(1, b"ok\\n")
''', ns)
sys.addaudithook(ns.pop("Hook")())
"""
        res = script_helper.assert_python_ok("-c", code)
        self.assertEqual(res.out.decode().splitlines(), ["ok"])

    def test_bug1b_monitoring_callback_del_codec_lookup(self):
        code = r"""
import sys, os, codecs

codecs.lookup("cp1252")
ns = {"__name__": "late", "lookup": codecs.lookup, "write": os.write}
exec('''
class CB:
    def __call__(self, *args):
        pass
    def __del__(self, lookup=lookup, write=write):
        lookup("cp1252")
        write(1, b"ok\\n")
''', ns)
sys.monitoring.use_tool_id(5, "late_tool")
sys.monitoring.register_callback(5, sys.monitoring.events.PY_START, ns.pop("CB")())
"""
        res = script_helper.assert_python_ok("-c", code)
        self.assertEqual(res.out.decode().splitlines(), ["ok"])

    def test_n02a_audit_hook_del_utf8_lookup(self):
        code = r"""
import codecs, os, sys

_write = os.write
_lookup = codecs.lookup

class Hook:
    def __call__(self, event, args):
        pass
    def __del__(self, _w=_write, _lookup=_lookup):
        c = _lookup("utf-8")
        _w(1, f"CODEC_OK:{c.name}\n".encode("ascii"))

sys.addaudithook(Hook())
"""
        res = script_helper.assert_python_ok("-c", code)
        self.assertEqual(res.out.decode().splitlines(), ["CODEC_OK:utf-8"])

    @unittest.skipUnless(hasattr(os, "register_at_fork"), "requires os.register_at_fork")
    def test_n02b_at_fork_del_compile_before_ast_fini(self):
        code = r"""
import os

_write = os.write
_compile = compile

class Hook:
    def __call__(self):
        pass
    def __del__(self, _w=_write, _c=_compile):
        code = _c("1 + 2", "<late>", "eval")
        _w(1, f"COMPILE_OK:{code.co_name}\n".encode("ascii"))

os.register_at_fork(before=Hook())
"""
        res = script_helper.assert_python_ok("-c", code)
        self.assertEqual(res.out.decode().splitlines(), ["COMPILE_OK:<module>"])

    def test_n02c_sysdict_clear_drains_before_builtins_clear(self):
        code = r"""
import builtins, os, sys, _warnings

_write = os.write
_sysdict = sys.__dict__
_bdict = builtins.__dict__
_len = len

class S:
    def __del__(self, _w=_write, _bd=_bdict, _len=_len):
        _w(1, f"custom={_bd.get('_r68_val')} bdict_len={_len(_bd)}\n".encode("ascii"))

class W:
    def __del__(self, _sd=_sysdict, _bd=_bdict, _S=S):
        _bd["_r68_val"] = 12345
        _sd["_r68_s"] = _S()

_warnings._onceregistry[W()] = 1
"""
        res = script_helper.assert_python_ok("-c", code)
        line = res.out.decode().strip()
        self.assertTrue(line.startswith("custom=12345 bdict_len="), line)
        bdict_len = int(line.split("bdict_len=")[1])
        self.assertGreater(bdict_len, 100)

    @unittest.skipIf(_testcapi is None or not hasattr(_testcapi, "run_in_subinterp"),
                     "requires _testcapi.run_in_subinterp")
    def test_subinterp_monitoring_and_warnings_shutdown(self):
        sub_code = r"""
import codecs, sys, warnings, _warnings

codecs.lookup("cp1252")
class CB:
    def __call__(self, *args):
        pass
    def __del__(self, _lookup=codecs.lookup):
        _lookup("cp1252")

sys.monitoring.use_tool_id(5, "sub_tool")
sys.monitoring.register_callback(5, sys.monitoring.events.PY_START, CB())

class F(tuple):
    def __del__(self, _warn=_warnings.warn):
        try:
            _warn("late")
        except ValueError:
            pass

warnings.filters.append(F(("default", None, Warning, None, 999999999)))
"""
        for _ in range(3):
            self.assertEqual(_testcapi.run_in_subinterp(sub_code), 0)


class TestR68WarningsFiniDrain(unittest.TestCase):
    def test_bug2_warnings_filters_del_calls_warn_no_segv(self):
        # Exact Opus R68 Bug 2 repro with _VE=ValueError bound so __del__
        # verifies the exact ValueError raised when st->filters is cleared
        # while st->context is still valid.
        code = r"""
import os, warnings, _warnings

ns = {"__name__": "late", "warn": _warnings.warn, "write": os.write}
exec('''
class F(tuple):
    def __del__(self, warn=warn, write=write, _VE=ValueError):
        try:
            warn("late")
        except _VE:
            write(1, b"exc:ValueError\\n")
        write(1, b"ok\\n")
''', ns)
warnings.filters.append(
    ns.pop("F")(("default", None, Warning, None, 999999999)))
"""
        res = script_helper.assert_python_ok("-c", code)
        self.assertEqual(res.out.decode().splitlines(), ["exc:ValueError", "ok"])

    def test_warnings_onceregistry_and_sysdict_late_warn_no_segv(self):
        code = r"""
import os, sys, _warnings

_write = os.write
_warn = _warnings.warn
_sysdict = sys.__dict__

class LateSysDict:
    def __del__(self, _warn=_warn, _write=_write, _VE=ValueError):
        try:
            _warn("late_sysdict")
        except _VE:
            _write(1, b"sysdict:ValueError\n")

class LateOnce:
    def __del__(self, _warn=_warn, _write=_write, _VE=ValueError,
                _sd=_sysdict, _S=LateSysDict):
        try:
            _warn("late_once")
        except _VE:
            _write(1, b"once:ValueError\n")
        _sd["_r68_late_warn"] = _S()

_warnings._onceregistry[LateOnce()] = 1
"""
        res = script_helper.assert_python_ok("-c", code)
        self.assertEqual(
            res.out.decode().splitlines(),
            ["once:ValueError", "sysdict:ValueError"],
        )


class TestR68TraceRecordCodeRetention(unittest.TestCase):
    def test_bug4_trace_record_releases_dead_code(self):
        def make():
            ns = {}
            exec(
                "def f():\n"
                "    s = 0\n"
                "    for i in range(200000):\n"
                "        s += i\n"
                "    return s\n",
                ns,
            )
            return ns.pop("f")

        f = make()
        self.assertEqual(f(), 19999900000)
        w = weakref.ref(f.__code__)
        del f
        gc.collect()
        self.assertIsNone(w())
        if (_testinternalcapi is not None
                and hasattr(_testinternalcapi, "trace_last_log")):
            # Stale log referencing freed code object must not return dangling
            # code pointers.
            self.assertIsNone(_testinternalcapi.trace_last_log())

    def test_bug4_trace_record_releases_dead_callee_code(self):
        def make():
            ns = {}
            exec(
                "def helper(x):\n"
                "    return x + 1\n"
                "def f():\n"
                "    s = 0\n"
                "    for i in range(200000):\n"
                "        s = helper(s)\n"
                "    return s\n",
                ns,
            )
            return ns["f"], ns["helper"]

        f, helper = make()
        self.assertEqual(f(), 200000)
        wf = weakref.ref(f.__code__)
        wh = weakref.ref(helper.__code__)
        del f, helper
        gc.collect()
        self.assertIsNone(wf())
        if (_testinternalcapi is not None
                and hasattr(_testinternalcapi, "trace_reclaim")):
            _testinternalcapi.trace_reclaim()
            gc.collect()
            self.assertIsNone(wh())

    def test_bug4_aborted_trace_record_releases_callee_immediately(self):
        # An aborted recording installs no compiled trace, so both root and
        # callee code objects must be collected immediately after del + gc.
        def make():
            ns = {}
            exec(
                "def helper(x):\n"
                "    if x == 199999:\n"
                "        return -1\n"
                "    return x + 1\n"
                "def f():\n"
                "    s = 0\n"
                "    for i in range(200000):\n"
                "        s = helper(s)\n"
                "        if s < 0:\n"
                "            return s\n"
                "    return s\n",
                ns,
            )
            return ns["f"], ns["helper"]

        f, helper = make()
        self.assertEqual(f(), -1)
        wf = weakref.ref(f.__code__)
        wh = weakref.ref(helper.__code__)
        del f, helper
        gc.collect()
        self.assertIsNone(wf())
        if (_testinternalcapi is not None
                and hasattr(_testinternalcapi, "trace_reclaim")):
            _testinternalcapi.trace_reclaim()
            gc.collect()
        self.assertIsNone(wh())


class TestR68MonitoringInstrumentationFixes(unittest.TestCase):
    def test_bug5_pending_call_disable_multitools_c_return(self):
        M = sys.monitoring
        E = M.events
        A, B = 1, 2
        log = []

        def target():
            M.set_events(B, E.CALL | E.C_RETURN | E.C_RAISE)

        def a_call(code, off, fn, arg):
            if code is target.__code__:
                log.append("A CALL")
                return M.DISABLE

        def a_ret(code, off, fn, arg):
            if code is target.__code__:
                log.append("A C_RETURN")

        M.use_tool_id(A, "A")
        M.use_tool_id(B, "B")
        M.register_callback(A, E.CALL, a_call)
        M.register_callback(A, E.C_RETURN, a_ret)
        M.set_events(A, E.CALL | E.C_RETURN | E.C_RAISE)
        try:
            target()
        finally:
            M.set_events(A, 0)
            M.set_events(B, 0)
            M.register_callback(A, E.CALL, None)
            M.register_callback(A, E.C_RETURN, None)
            M.free_tool_id(A)
            M.free_tool_id(B)

        self.assertEqual(log, ["A CALL"])

    def test_bug5_pending_call_disable_multitools_c_raise(self):
        M = sys.monitoring
        E = M.events
        A, B = 1, 2
        log = []

        def target():
            # Enable tool B and raise inside a C call (int with bad base)
            M.set_events(B, E.CALL | E.C_RETURN | E.C_RAISE)
            try:
                int("not-an-int")
            except ValueError:
                pass

        def a_call(code, off, fn, arg):
            if code is target.__code__:
                log.append(("A CALL", getattr(fn, "__name__", "")))
                return M.DISABLE

        def a_raise(code, off, fn, arg):
            if code is target.__code__:
                log.append(("A C_RAISE", getattr(fn, "__name__", "")))

        M.use_tool_id(A, "A")
        M.use_tool_id(B, "B")
        M.register_callback(A, E.CALL, a_call)
        M.register_callback(A, E.C_RAISE, a_raise)
        M.set_events(A, E.CALL | E.C_RETURN | E.C_RAISE)
        try:
            target()
        finally:
            M.set_events(A, 0)
            M.set_events(B, 0)
            M.register_callback(A, E.CALL, None)
            M.register_callback(A, E.C_RAISE, None)
            M.free_tool_id(A)
            M.free_tool_id(B)

        self.assertNotIn(("A C_RAISE", "set_events"), log)
        self.assertNotIn(("A C_RAISE", "int"), log)

    def test_bug6_self_unregistering_callback_del_not_monitored(self):
        M = sys.monitoring
        E = M.events
        T = 3
        seen = []
        del_ran = []

        class CB:
            def __call__(self, code, offset):
                if code.co_name == "f":
                    M.register_callback(T, E.PY_START, None)

            def __del__(self):
                del_ran.append(True)

        def on_return(code, offset, value):
            seen.append(code.co_name)

        def f():
            pass

        M.use_tool_id(T, "t")
        M.register_callback(T, E.PY_START, CB())
        M.register_callback(T, E.PY_RETURN, on_return)
        M.set_events(T, E.PY_START | E.PY_RETURN)
        try:
            f()
        finally:
            M.set_events(T, 0)
            M.register_callback(T, E.PY_START, None)
            M.register_callback(T, E.PY_RETURN, None)
            M.free_tool_id(T)

        self.assertEqual(del_ran, [True])
        self.assertNotIn("__del__", seen)
        self.assertIn("f", seen)

    def test_bug6_self_unregistering_branch_callback_del_not_monitored(self):
        M = sys.monitoring
        E = M.events
        T = 3
        seen = []
        del_ran = []

        class BranchCB:
            def __call__(self, code, offset, dest):
                if code.co_name == "g":
                    M.register_callback(T, E.BRANCH, None)

            def __del__(self):
                del_ran.append(True)

        def on_return(code, offset, value):
            seen.append(code.co_name)

        def g(x):
            if x:
                return 1
            return 2

        M.use_tool_id(T, "t_branch")
        M.register_callback(T, E.BRANCH, BranchCB())
        M.register_callback(T, E.PY_RETURN, on_return)
        M.set_events(T, E.BRANCH | E.PY_RETURN)
        try:
            self.assertEqual(g(True), 1)
        finally:
            M.set_events(T, 0)
            M.register_callback(T, E.BRANCH, None)
            M.register_callback(T, E.PY_RETURN, None)
            M.free_tool_id(T)

        self.assertEqual(del_ran, [True])
        self.assertNotIn("__del__", seen)
        self.assertIn("g", seen)

    def test_bug6_self_unregistering_raising_callback_preserves_exception(self):
        M = sys.monitoring
        E = M.events
        T = 3
        del_ran = []

        class RaisingCB:
            def __call__(self, code, offset):
                if code.co_name == "f":
                    M.register_callback(T, E.PY_START, None)
                    raise RuntimeError("boom")

            def __del__(self):
                del_ran.append(True)

        def f():
            pass

        M.use_tool_id(T, "t_raise")
        M.register_callback(T, E.PY_START, RaisingCB())
        M.set_events(T, E.PY_START)
        try:
            with self.assertRaisesRegex(RuntimeError, "boom"):
                f()
        finally:
            M.set_events(T, 0)
            M.register_callback(T, E.PY_START, None)
            M.free_tool_id(T)

        gc.collect()
        self.assertEqual(del_ran, [True])


if __name__ == "__main__":
    unittest.main()
