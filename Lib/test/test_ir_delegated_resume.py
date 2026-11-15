"""Direct execution of the admitted delegated RESUME/no-interrupt backedge."""

import gc
import marshal
import sys
import sysconfig
import types
import unittest

from test import support
from test.support import import_helper
from test.support.ir_semantics import position_parts, position_table
from test.test_ir_admission import construct, replace_word


_testinternalcapi = import_helper.import_module("_testinternalcapi")
REFINED = (not support.Py_DEBUG and not sysconfig.get_config_var("Py_GIL_DISABLED")
           and not sysconfig.get_config_var("WITH_DTRACE") and sys.platform != "emscripten")


def delegate(child):
    return (yield from child)


def routes(code):
    return code, construct(code), code.replace(), marshal.loads(marshal.dumps(code))


def resume_site(code):
    rows = _testinternalcapi.get_ir(code)
    return next(i for i, row in enumerate(rows)
                if row[0] == "RESUME" and row[1] == 2
                and rows[i - 1][0] == "YIELD_DELEGATED")


def leaf(marker, seen):
    try:
        raise LookupError("handled in leaf")
    except LookupError as handled:
        sent = yield marker
        seen.append(sys.exception() is handled)
        yield sent
        return sent


class DelegatedResumeTests(unittest.TestCase):
    def assert_refinement(self, code, site, expected=REFINED):
        rows = _testinternalcapi.get_ir(code, True)
        self.assertEqual(rows[site][0] == "RESUME_DELEGATED", expected)
        self.assertEqual(rows[site][1:], _testinternalcapi.get_ir(code)[site][1:])

    def test_all_image_routes_keep_original_suspension_and_send(self):
        for code in routes(delegate.__code__):
            with self.subTest(code=code):
                call = types.FunctionType(code, globals())
                site = resume_site(code)
                for _ in range(12):
                    marker, sent = object(), object()
                    seen = []
                    child = leaf(marker, seen)
                    outer = call(child)
                    try:
                        self.assertIs(next(outer), marker)
                        self.assertIs(outer.gi_yieldfrom, child)
                        self.assertEqual(outer.gi_frame.f_lasti, site)
                        self.assert_refinement(code, site)
                        self.assertIs(outer.send(sent), sent)
                        self.assertEqual(seen, [True])
                        with self.assertRaises(StopIteration) as stopped:
                            next(outer)
                        self.assertIs(stopped.exception.value, sent)
                    finally:
                        outer.close()

    def test_source_positions_do_not_limit_selection(self):
        code = delegate.__code__
        locations, records = position_parts(code.co_linetable)
        self.assertTrue(records)
        positions = [(code.co_firstlineno + i, code.co_firstlineno + i, 1, 2)
                     for i in range(len(records))]
        code = code.replace(co_linetable=position_table(locations, positions))
        call = types.FunctionType(code, globals())
        outer = call(iter((17,)))
        try:
            self.assertEqual(next(outer), 17)
            self.assert_refinement(code, resume_site(code))
        finally:
            outer.close()

    def test_changed_resume_argument_remains_ordinary(self):
        code = delegate.__code__
        site = resume_site(code)
        row = list(_testinternalcapi.get_ir(code)[site])
        row[1] = 3
        code = code.replace(co_code=replace_word(code, site, row),
                            co_exceptiontable=code.co_exceptiontable)
        call = types.FunctionType(code, globals())
        outer = call(iter((17,)))
        try:
            self.assertEqual(next(outer), 17)
            self.assert_refinement(code, site, False)
            with self.assertRaises(StopIteration):
                next(outer)
        finally:
            outer.close()

    def test_monitoring_enabled_while_suspended_restores_both_sites(self):
        mon = sys.monitoring
        tool = mon.PROFILER_ID
        for extra_event in (mon.events.INSTRUCTION, mon.events.LINE):
            code = delegate.__code__.replace()
            site = resume_site(code)
            call = types.FunctionType(code, globals())
            outer = call(leaf(object(), []))
            resumed, observed = [], []
            mon.use_tool_id(tool, "delegated-resume")

            def on_resume(current, offset):
                resumed.append(offset)

            def observer(current, offset):
                observed.append(offset)

            try:
                next(outer)
                self.assert_refinement(code, site)
                mon.register_callback(tool, mon.events.PY_RESUME, on_resume)
                mon.register_callback(tool, extra_event, observer)
                mon.set_local_events(tool, code, mon.events.PY_RESUME | extra_event)
                outer.send(None)
                self.assertIn(site, resumed)
                if extra_event == mon.events.INSTRUCTION:
                    self.assertIn(site + 1, observed)
                else:
                    # LINE need not emit on this same-line resume; its wrappers
                    # must still be restored when monitoring is enabled.
                    rows = _testinternalcapi.get_ir(code, True)
                    self.assertEqual(rows[site - 1][0], "INSTRUMENTED_LINE")
                self.assert_refinement(code, site, False)
                mon.set_local_events(tool, code, 0)
                with self.assertRaises(StopIteration):
                    next(outer)
                self.assert_refinement(code, site)
            finally:
                outer.close()
                mon.set_local_events(tool, code, 0)
                mon.register_callback(tool, mon.events.PY_RESUME, None)
                mon.register_callback(tool, extra_event, None)
                mon.free_tool_id(tool)

    def test_trace_enabled_while_suspended_observes_resume(self):
        code = delegate.__code__.replace()
        call = types.FunctionType(code, globals())
        outer = call(leaf(object(), []))
        seen = []

        def trace(frame, event, arg):
            if frame.f_code is code:
                seen.append(event)
            return trace

        previous = sys.gettrace()
        try:
            next(outer)
            sys.settrace(trace)
            outer.send(None)
            self.assertIn("call", seen)
            self.assertIn("return", seen)
        finally:
            sys.settrace(previous)
            outer.close()

    def test_nested_custom_throw_close_and_error_lasti(self):
        marker = object()
        closed = []

        def child():
            try:
                try:
                    yield marker
                except ValueError as error:
                    yield error
            finally:
                closed.append(True)

        outer = delegate(delegate(child()))
        try:
            self.assertIs(next(outer), marker)
            error = ValueError("through delegate")
            self.assertIs(outer.throw(error), error)
        finally:
            outer.close()
        self.assertEqual(closed, [True])
        self.assertEqual(list(delegate(iter((1, 2)))), [1, 2])

        def fail():
            yield marker
            raise RuntimeError("leaf failed")

        outer = delegate(fail())
        try:
            self.assertIs(next(outer), marker)
            try:
                next(outer)
            except RuntimeError as error:
                self.assertEqual(str(error), "leaf failed")
                tb = error.__traceback__
                while tb.tb_frame.f_code is not delegate.__code__:
                    tb = tb.tb_next
                rows = _testinternalcapi.get_ir(delegate.__code__)
                self.assertEqual(rows[tb.tb_lasti][0], "SEND")
            else:
                self.fail("leaf error did not propagate")
        finally:
            outer.close()

    def test_resume_input_finalizer_can_change_observation(self):
        mon = sys.monitoring
        tool = mon.PROFILER_ID
        code = delegate.__code__.replace()
        call = types.FunctionType(code, globals())
        seen = []

        class Sent:
            def __del__(self):
                mon.set_local_events(tool, code, mon.events.INSTRUCTION)
                seen.append("disposed")
                gc.collect()

        def ignore_sent():
            yield 1
            yield 2

        def on_instruction(current, offset):
            seen.append(offset)

        mon.use_tool_id(tool, "delegated-resume-input")
        mon.register_callback(tool, mon.events.INSTRUCTION, on_instruction)
        outer = call(ignore_sent())
        try:
            self.assertEqual(next(outer), 1)
            self.assertEqual(outer.send(Sent()), 2)
            self.assertIn("disposed", seen)
            self.assert_refinement(code, resume_site(code), False)
        finally:
            outer.close()
            mon.set_local_events(tool, code, 0)
            mon.register_callback(tool, mon.events.INSTRUCTION, None)
            mon.free_tool_id(tool)

    def test_private_handler_and_malformed_target_reject_on_public_routes(self):
        code = delegate.__code__
        site = resume_site(code)
        rows = _testinternalcapi.get_ir(code)
        cases = [
            (site, ("RESUME_DELEGATED", *rows[site][1:]), "execution-only delegated resume"),
            (site + 1, (rows[site + 1][0], 0, 0, 4095, 4095), "branch target"),
        ]
        for at, row, message in cases:
            changed = replace_word(code, at, row)
            for route in (construct, lambda co, **kw: co.replace(**kw)):
                with self.subTest(row=row, route=route):
                    with self.assertRaisesRegex(ValueError, message):
                        route(code, co_code=changed, co_exceptiontable=code.co_exceptiontable)
            payload = marshal.dumps(code)
            self.assertEqual(payload.count(code.co_code), 1)
            with self.assertRaisesRegex(ValueError, message):
                marshal.loads(payload.replace(code.co_code, changed, 1))


if __name__ == "__main__":
    unittest.main()
