"""Private immediate-await lifecycle and observation controls."""

import gc
import inspect
import marshal
import threading
import types
import weakref
import sys
import unittest

import _testinternalcapi
from test import support
from test.test_ir_admission import construct, replace_word
from test.test_ir_call_roles import routes
from test.test_ir_transfer_admission import encoded


ROUNDS = _testinternalcapi.SPECIALIZATION_THRESHOLD + 20
ACTIVE = "CALL_AWAIT_EXACT_ARGS"


def functions(source, **namespace):
    exec(source, namespace)
    return namespace


def finish(coroutine):
    try:
        coroutine.send(None)
    except StopIteration as stopped:
        return stopped.value
    finally:
        coroutine.close()
    raise AssertionError("coroutine unexpectedly suspended")


def handlers(function):
    return [row[0] for row in _testinternalcapi.get_ir(function.__code__, True)]


def check_gc():
    gc.collect()
    return _testinternalcapi.gc_verify()


def attempt_send_ancestor_redirect(code, outcomes):
    frame = sys._getframe(1)
    while frame is not None and frame.f_code is not code:
        frame = frame.f_back
    if frame is None:
        outcomes.append((None, "missing SEND frame"))
        return
    line, site = frame.f_lineno, frame.f_lasti

    def probe():
        return None

    def trace(current, event, arg):
        if current.f_code is probe.__code__ and event == "line":
            # Exercise the early same-line setter path under a real nested
            # LINE event, not the no-trace or wrong-line rejection.
            try:
                frame.f_lineno = line
            except ValueError:
                outcomes.append((site, "rejected"))
            else:
                outcomes.append((site, "accepted"))
        return trace

    previous = sys.gettrace()
    sys.settrace(trace)
    try:
        probe()
    finally:
        sys.settrace(previous)


@unittest.skipIf(support.Py_GIL_DISABLED, "private await currently requires the GIL")
class DeferredAwaitTests(unittest.TestCase):
    def warm(self, parent, *args):
        _testinternalcapi.get_feedback(parent.__code__, 0)
        self.assertIn("CALL_AWAIT_PENDING", handlers(parent))
        for _ in range(ROUNDS):
            finish(parent(*args))
        self.assertIn(ACTIVE, handlers(parent))

    def test_synchronous_aliases_zero_many_arguments_and_public_routes(self):
        for count in (0, 1, 12):
            names = [f"a{i}" for i in range(count)]
            arguments = ", ".join(names)
            result = "(" + arguments + ("," if count == 1 else "") + ")"
            ns = functions(f"async def leaf({arguments}):\n    return {result}\n"
                           f"async def parent({arguments}):\n"
                           f"    return await leaf({arguments})\n")
            template = ns["parent"].__code__
            marker = object()
            args = (marker,) * count
            for code in routes(template):
                parent = types.FunctionType(code, ns)
                self.warm(parent, *args)
                returned = finish(parent(*args))
                self.assertEqual(len(returned), count)
                self.assertTrue(all(item is marker for item in returned))
                self.assertEqual(check_gc(), [])

    def test_only_send_continuation_accepts_an_interior_block_entry(self):
        ns = functions("async def leaf(payload):\n    return payload\n"
                       "async def parent(payload):\n    return await leaf(payload)\n")
        template = ns["parent"].__code__
        words = _testinternalcapi.get_ir(template)
        call = next(i for i, row in enumerate(words) if row[0] == "CALL_NO_SELF")
        self.assertEqual([row[0] for row in words[call + 1:call + 4]],
                         ["GET_AWAITABLE", "LOAD_COMMON_CONSTANT", "SEND"])
        self.assertTrue(any(row[0] == "JUMP_BACKWARD_NO_INTERRUPT" and
                            row[3:] == (call + 3, 0) for row in words))
        for offset in (1, 2, 3):
            # An unreachable real branch changes only the cold entry graph.
            # These admitted images are inspected, never executed.
            code = template.replace(
                co_code=encoded([*words, ("IR_JUMP", 0, 0, call + offset)]),
                co_linetable=b"", co_exceptiontable=b"")
            for admitted in routes(code):
                with self.subTest(offset=offset, code=admitted):
                    _testinternalcapi.get_feedback(admitted, 0)
                    selected = [row[0] for row in
                                _testinternalcapi.get_ir(admitted, True)]
                    self.assertEqual("CALL_AWAIT_PENDING" in selected, offset == 3)
                    self.assertNotIn(ACTIVE, selected)

    def test_bare_yield_callees_decline_even_when_unreachable(self):
        factory = functions("def factory():\n"
                            "    async def leaf(payload):\n        return payload\n"
                            "    return leaf\n")["factory"]
        factory_code = factory.__code__
        supported = next(value for value in factory_code.co_consts
                         if isinstance(value, types.CodeType))
        generator = functions("def leaf(payload):\n"
                              "    received = yield payload\n"
                              "    return received\n")["leaf"].__code__
        reachable = generator.replace(
            co_flags=(generator.co_flags & ~inspect.CO_GENERATOR) |
                     inspect.CO_COROUTINE)
        words = _testinternalcapi.get_ir(supported)
        scratch = supported.co_nlocals
        self.assertGreaterEqual(supported.co_stacksize, 1)
        self.assertFalse(any(row[0] == "YIELD_VALUE" for row in words))
        # The original body returns before this structurally valid tail.
        # Its yield is never executed, but whole-callee coverage must see it.
        unreachable = supported.replace(
            co_code=encoded([*words, ("YIELD_VALUE", scratch, scratch, 0),
                             ("RETURN_VALUE", scratch)]),
            co_linetable=b"", co_exceptiontable=b"")
        token, reply = object(), object()
        for kind, template in (("supported", supported),
                               ("reachable", reachable),
                               ("unreachable", unreachable)):
            for code in routes(template):
                with self.subTest(kind=kind, code=code):
                    # MAKE_FUNCTION supplies a real function version. Direct
                    # FunctionType(callee_code, ...) would hide a bad gate
                    # behind the unrelated unset-version fallback.
                    constants = tuple(code if value is supported else value
                                      for value in factory_code.co_consts)
                    creator = types.FunctionType(
                        factory_code.replace(co_consts=constants), {})
                    leaf = creator()
                    self.assertIs(leaf.__code__, code)
                    ns = functions("async def parent(payload):\n"
                                   "    return await leaf(payload)\n", leaf=leaf)
                    parent = ns["parent"]
                    if kind == "supported":
                        self.warm(parent, token)
                        self.assertIs(finish(parent(token)), token)
                        continue
                    _testinternalcapi.get_feedback(parent.__code__, 0)
                    self.assertIn("CALL_AWAIT_PENDING", handlers(parent))
                    for _ in range(ROUNDS):
                        if kind == "unreachable":
                            self.assertIs(finish(parent(token)), token)
                            continue
                        suspended = parent(token)
                        try:
                            self.assertIs(suspended.send(None), token)
                            self.assertIsInstance(suspended.cr_await,
                                                  types.CoroutineType)
                            with self.assertRaises(StopIteration) as stopped:
                                suspended.send(reply)
                            self.assertIs(stopped.exception.value, reply)
                        finally:
                            suspended.close()
                    selected = handlers(parent)
                    self.assertIn("CALL_NO_SELF_PY_EXACT_ARGS", selected)
                    self.assertNotIn(ACTIVE, selected)
                    self.assertEqual(check_gc(), [])

    def test_send_specialization_keeps_the_existing_private_head(self):
        ns = functions("async def leaf(payload):\n    return payload\n"
                       "async def parent(payload):\n    return await leaf(payload)\n")
        parent = ns["parent"]
        _testinternalcapi.get_feedback(parent.__code__, 0)
        self.assertIn("CALL_AWAIT_PENDING", handlers(parent))
        marker = object()
        for _ in range(ROUNDS):
            self.assertIs(finish(parent(marker)), marker)
            selected = handlers(parent)
            if ACTIVE in selected and "SEND_GEN" in selected:
                break
        else:
            self.fail("CALL and SEND specialization lost their shared certificate")
        self.assertIs(finish(parent(marker)), marker)
        self.assertIn(ACTIVE, handlers(parent))
        self.assertIn("SEND_GEN", handlers(parent))

    def test_recursive_completion_exception_context_and_traceback(self):
        ns = functions("async def leaf(n, payload):\n"
                       "    if n:\n        return await leaf(n - 1, payload)\n"
                       "    return payload\n"
                       "async def parent(n, payload):\n"
                       "    return await leaf(n, payload)\n")
        marker = object()
        self.warm(ns["parent"], 8, marker)
        self.assertIs(finish(ns["parent"](30, marker)), marker)
        error = functions("async def leaf(error):\n    raise error\n"
                          "async def parent(error):\n    return await leaf(error)\n")
        exception = ValueError("private child")
        for _ in range(ROUNDS):
            with self.assertRaises(ValueError):
                finish(error["parent"](exception))
            exception.__traceback__ = None
        self.assertIn(ACTIVE, handlers(error["parent"]))
        try:
            finish(error["parent"](exception))
        except ValueError as caught:
            self.assertIs(caught, exception)
            traceback = caught.__traceback__
        else:
            self.fail("private child did not raise ValueError")
        frames = []
        while traceback is not None:
            if traceback.tb_frame.f_code is error["leaf"].__code__:
                frames.append(traceback.tb_frame)
            traceback = traceback.tb_next
        self.assertTrue(frames)
        self.assertTrue(all(frame.f_generator is None for frame in frames))
        exception.__traceback__ = None
        frames.clear()
        self.assertEqual(check_gc(), [])

    def test_frame_proxy_and_late_identity_preserve_effective_running_state(self):
        state = {"armed": False, "frames": []}

        def observe():
            frame = sys._getframe(1)
            state["frames"].append(frame)
            frame.f_locals["mutable"] = 42
            if state["armed"]:
                identity = frame.f_generator
                self.assertIs(identity.cr_frame, frame)
                self.assertTrue(identity.cr_running)
                self.assertIsNone(identity.cr_await)
                with self.assertRaisesRegex(ValueError, "already executing"):
                    identity.send(None)
                state["identity"] = weakref.ref(identity)
            gc.collect()

        ns = functions("async def leaf(payload):\n    mutable = 0\n"
                       "    observe()\n    return payload, mutable\n"
                       "async def parent(payload):\n    return await leaf(payload)\n",
                       observe=observe)
        marker = object()
        self.warm(ns["parent"], marker)
        state["frames"].clear()
        state["armed"] = True
        self.assertEqual(finish(ns["parent"](marker)), (marker, 42))
        self.assertIsNone(state["frames"][-1].f_generator)
        state["frames"].clear()
        self.assertEqual(check_gc(), [])
        self.assertIsNone(state["identity"]())

    def test_true_suspension_promotes_chain_for_send_throw_and_close(self):
        token = object()
        state = {"suspend": False, "closed": 0}

        class Pause:
            def __await__(self):
                yield token
                return 7

        ns = functions("async def leaf():\n    try:\n"
                       "        if state['suspend']:\n            return await Pause()\n"
                       "        return 7\n"
                       "    finally:\n        state['closed'] += 1\n"
                       "async def middle():\n    return await leaf()\n"
                       "async def parent():\n    return await middle()\n",
                       state=state, Pause=Pause)
        self.warm(ns["parent"])
        self.assertIn(ACTIVE, handlers(ns["middle"]))
        state["suspend"] = True
        for mode in ("send", "throw", "close"):
            with self.subTest(mode=mode):
                parent = ns["parent"]()
                try:
                    self.assertIs(parent.send(None), token)
                    middle = parent.cr_await
                    leaf = middle.cr_await
                    self.assertIsInstance(middle, types.CoroutineType)
                    self.assertIsInstance(leaf, types.CoroutineType)
                    self.assertFalse(middle.cr_running)
                    self.assertFalse(leaf.cr_running)
                    self.assertEqual(check_gc(), [])
                    if mode == "send":
                        self.assertEqual(finish(parent), 7)
                    elif mode == "throw":
                        with self.assertRaisesRegex(ValueError, "resume error"):
                            parent.throw(ValueError("resume error"))
                    else:
                        before = state["closed"]
                        parent.close()
                        self.assertEqual(state["closed"], before + 1)
                finally:
                    parent.close()

    def test_nested_c_reentry_suspends_only_inner_evaluator(self):
        state = {"armed": False}
        token = object()

        class Pause:
            def __await__(self):
                yield token

        inner = functions("async def leaf():\n    return await Pause()\n"
                          "async def parent():\n    return await leaf()\n", Pause=Pause)

        def reenter():
            if not state["armed"]:
                return
            outer_frame = sys._getframe(1)
            identity = outer_frame.f_generator
            nested = inner["parent"]()
            try:
                self.assertIs(nested.send(None), token)
                self.assertIs(identity.cr_frame, outer_frame)
                self.assertTrue(identity.cr_running)
                self.assertIsNone(identity.cr_await)
                self.assertEqual(check_gc(), [])
            finally:
                nested.close()

        for _ in range(ROUNDS):
            nested = inner["parent"]()
            try:
                self.assertIs(nested.send(None), token)
            finally:
                nested.close()
        self.assertIn(ACTIVE, handlers(inner["parent"]))
        outer = functions("async def leaf():\n    reenter()\n    return 42\n"
                          "async def parent():\n    return await leaf()\n", reenter=reenter)
        self.warm(outer["parent"])
        state["armed"] = True
        self.assertEqual(finish(outer["parent"]()), 42)
        self.assertEqual(check_gc(), [])

    def test_other_thread_observes_stable_frame_under_native_wait(self):
        state = {"armed": False}
        ready, release = threading.Event(), threading.Event()
        result = []

        def wait():
            if state["armed"]:
                state["frame"] = sys._getframe(1)
                ready.set()
                if not release.wait(5):
                    raise AssertionError("frame observer did not release worker")

        ns = functions("async def leaf():\n    wait()\n    return 42\n"
                       "async def parent():\n    return await leaf()\n", wait=wait)
        self.warm(ns["parent"])
        state["armed"] = True
        thread = threading.Thread(target=lambda: result.append(finish(ns["parent"]())))
        thread.start()
        try:
            self.assertTrue(ready.wait(5))
            frame = state["frame"]
            identity = frame.f_generator
            self.assertIs(identity.cr_frame, frame)
            self.assertTrue(identity.cr_running)
            self.assertIsNone(identity.cr_await)
            self.assertEqual(check_gc(), [])
        finally:
            release.set()
            thread.join(5)
        self.assertFalse(thread.is_alive())
        self.assertEqual(result, [42])
        self.assertIsNone(identity.cr_frame)
        del state["frame"], frame, identity
        self.assertEqual(check_gc(), [])

    def test_late_monitoring_restores_every_covered_word(self):
        monitoring, tool = sys.monitoring, 5
        state = {"armed": False}
        observed = []

        def enable():
            if state["armed"]:
                monitoring.set_local_events(
                    tool, ns["parent"].__code__, monitoring.events.INSTRUCTION)

        ns = functions("async def leaf():\n    enable()\n    return 42\n"
                       "async def parent():\n    return await leaf()\n", enable=enable)
        monitoring.use_tool_id(tool, "private await invalidation")
        monitoring.register_callback(tool, monitoring.events.INSTRUCTION,
                                     lambda code, offset: observed.append(offset))
        try:
            self.warm(ns["parent"])
            state["armed"] = True
            self.assertEqual(finish(ns["parent"]()), 42)
            self.assertTrue(observed)
            self.assertNotIn(ACTIVE, handlers(ns["parent"]))
            self.assertNotIn("CALL_AWAIT_PENDING", handlers(ns["parent"]))
            self.assertEqual(check_gc(), [])
        finally:
            monitoring.set_local_events(tool, ns["parent"].__code__, 0)
            monitoring.register_callback(tool, monitoring.events.INSTRUCTION, None)
            monitoring.free_tool_id(tool)

    def test_identity_allocation_failure_preserves_private_frame(self):
        from test.support import import_helper
        testcapi = import_helper.import_module("_testcapi")
        state = {"armed": False}
        descriptor = types.FrameType.f_generator

        def observe():
            if not state["armed"]:
                return
            frame = sys._getframe(1)
            with self.assertRaises(MemoryError):
                testcapi.call_with_nomemory(0, 0, descriptor.__get__, frame)
            identity = frame.f_generator
            self.assertIs(identity.cr_frame, frame)
            self.assertTrue(identity.cr_running)
            self.assertEqual(check_gc(), [])

        ns = functions("async def leaf(payload):\n    observe()\n    return payload\n"
                       "async def parent(payload):\n    return await leaf(payload)\n",
                       observe=observe)
        marker = object()
        self.warm(ns["parent"], marker)
        state["armed"] = True
        self.assertIs(finish(ns["parent"](marker)), marker)
        self.assertEqual(check_gc(), [])

    def test_promotion_failure_is_caught_at_send_and_runs_finally(self):
        from test.support import import_helper
        testcapi = import_helper.import_module("_testcapi")
        state = {"armed": False, "finally": 0, "caught": 0}
        token = object()

        class Pause:
            def __await__(self):
                if state["armed"]:
                    # Fail the promotion allocation, allowing exception and
                    # iterator-close cleanup to allocate normally afterward.
                    testcapi.set_nomemory(0, 1)
                try:
                    yield token
                finally:
                    testcapi.remove_mem_hooks()

        ns = functions("async def leaf(payload):\n    try:\n"
                       "        if state['armed']:\n            await Pause()\n"
                       "        return payload\n"
                       "    except MemoryError:\n"
                       "        testcapi.remove_mem_hooks()\n"
                       "        state['caught'] += 1\n        return payload\n"
                       "    finally:\n        state['finally'] += 1\n"
                       "async def parent(payload):\n    return await leaf(payload)\n",
                       state=state, Pause=Pause, testcapi=testcapi)
        marker = object()
        self.warm(ns["parent"], marker)
        before = state["finally"]
        state["armed"] = True
        try:
            self.assertIs(finish(ns["parent"](marker)), marker)
        finally:
            testcapi.remove_mem_hooks()
            state["armed"] = False
        self.assertEqual(state["finally"], before + 1)
        self.assertEqual(state["caught"], 1)
        self.assertIs(finish(ns["parent"](marker)), marker)
        self.assertEqual(check_gc(), [])

    def test_creation_metadata_and_code_are_independently_owned(self):
        state = {"armed": False}
        replacement = functions("async def other(payload):\n    return None\n")["other"]

        def mutate():
            if not state["armed"]:
                return
            frame = sys._getframe(1)
            target = ns["leaf"]
            target.__name__ = "changed"
            target.__qualname__ = "changed.qualified"
            target.__code__ = replacement.__code__
            sys.set_coroutine_origin_tracking_depth(2)
            identity = frame.f_generator
            self.assertEqual(identity.__name__, "leaf")
            self.assertEqual(identity.__qualname__, "leaf")
            self.assertIsNone(identity.cr_origin)
            self.assertIs(identity.cr_frame.f_code, state["old_code"]())
            self.assertEqual(check_gc(), [])

        ns = functions("async def leaf(payload):\n    mutate()\n    return payload\n"
                       "async def parent(payload):\n    return await leaf(payload)\n",
                       mutate=mutate)
        marker = object()
        self.warm(ns["parent"], marker)
        state["old_code"] = weakref.ref(ns["leaf"].__code__)
        state["armed"] = True
        depth = sys.get_coroutine_origin_tracking_depth()
        try:
            self.assertIs(finish(ns["parent"](marker)), marker)
        finally:
            sys.set_coroutine_origin_tracking_depth(depth)
        self.assertEqual(check_gc(), [])
        self.assertIsNone(state["old_code"]())

    def test_defaults_origin_and_profile_keep_ordinary_fallback(self):
        for setup in ("defaults", "origin", "profile"):
            ns = functions("async def leaf(payload):\n    return payload\n"
                           "async def parent(payload):\n    return await leaf(payload)\n")
            marker = object()
            depth = sys.get_coroutine_origin_tracking_depth()
            profile = sys.getprofile()
            seen = []
            try:
                if setup == "defaults":
                    ns["leaf"].__defaults__ = (None,)
                elif setup == "origin":
                    sys.set_coroutine_origin_tracking_depth(2)
                else:
                    sys.setprofile(lambda frame, event, arg: seen.append(event))
                for _ in range(ROUNDS):
                    self.assertIs(finish(ns["parent"](marker)), marker)
                self.assertNotIn(ACTIVE, handlers(ns["parent"]))
                if setup == "profile":
                    self.assertTrue(seen)
            finally:
                sys.setprofile(profile)
                sys.set_coroutine_origin_tracking_depth(depth)

    def test_private_ids_are_not_public_images(self):
        ns = functions("async def leaf():\n    return 42\n"
                       "async def parent():\n    return await leaf()\n")
        code = ns["parent"].__code__
        words = _testinternalcapi.get_ir(code)
        site = next(i for i, row in enumerate(words) if row[0] == "CALL_NO_SELF")
        for handler in ("CALL_AWAIT_PENDING", ACTIVE):
            bad = words.copy()
            bad[site] = (handler, *bad[site][1:])
            replacement = encoded(bad)
            for route in (construct, lambda co, **kw: co.replace(**kw)):
                with self.assertRaisesRegex(ValueError, "learned|execution-only"):
                    route(code, co_code=replacement, co_exceptiontable=b"")
            payload = marshal.dumps(code)
            self.assertEqual(payload.count(code.co_code), 1)
            with self.assertRaisesRegex(ValueError, "learned|execution-only"):
                marshal.loads(payload.replace(code.co_code, replacement, 1))

        # The dispatch-only continuation has no public instruction format or
        # opcode-map spelling. Inject its reserved numeric ID directly.
        replacement = replace_word(code, site, (385, *words[site][1:]))
        for route in (construct, lambda co, **kw: co.replace(**kw)):
            with self.assertRaisesRegex(ValueError, "execution-only"):
                route(code, co_code=replacement, co_exceptiontable=b"")
        payload = marshal.dumps(code)
        with self.assertRaisesRegex(ValueError, "execution-only"):
            marshal.loads(payload.replace(code.co_code, replacement, 1))

    def test_native_alias_survives_armed_send_observation_and_terminal_detach(self):
        state = {"armed": False}
        token = object()
        monitoring, tool = sys.monitoring, 5

        def observe():
            frame = sys._getframe(1)
            while frame.f_code is not ns["leaf"].__code__:
                frame = frame.f_back
                self.assertIsNotNone(frame)
            identity = frame.f_generator
            self.assertIs(identity.cr_frame, frame)
            self.assertTrue(identity.cr_running)
            self.assertIsNone(identity.cr_await)
            self.assertIsInstance(frame.f_lineno, int)
            state["frame"], state["identity"] = frame, identity
            monitoring.set_local_events(tool, frame.f_code, monitoring.events.INSTRUCTION)

        class Pause:
            def __await__(self):
                if state["armed"]:
                    _testinternalcapi.check_await_yield_native_alias(observe)
                    yield token
                return 42

        ns = functions("async def leaf():\n    return await Pause()\n"
                       "async def parent():\n    return await leaf()\n", Pause=Pause)
        monitoring.use_tool_id(tool, "armed SEND native alias")
        monitoring.register_callback(tool, monitoring.events.INSTRUCTION,
                                     lambda code, offset: None)
        try:
            with self.assertRaisesRegex(AssertionError, "no armed private SEND"):
                _testinternalcapi.check_await_yield_native_alias(lambda: None)
            self.warm(ns["parent"])
            state["armed"] = True
            coroutine = ns["parent"]()
            try:
                self.assertIs(coroutine.send(None), token)
                frame, identity = state["frame"], state["identity"]
                self.assertIs(identity.cr_frame, frame)
                self.assertFalse(identity.cr_running)
                self.assertIsNotNone(identity.cr_await)
                self.assertIs(coroutine.cr_await, identity)
                with self.assertRaises(StopIteration) as stopped:
                    coroutine.send(None)
                self.assertEqual(stopped.exception.value, 42)
                self.assertIsNone(identity.cr_frame)
                self.assertIs(frame.f_code, ns["leaf"].__code__)
            finally:
                coroutine.close()
        finally:
            state["armed"] = False
            monitoring.set_local_events(tool, ns["leaf"].__code__, 0)
            monitoring.register_callback(tool, monitoring.events.INSTRUCTION, None)
            monitoring.free_tool_id(tool)
        state.clear()
        self.assertEqual(check_gc(), [])

    def test_generic_send_callouts_cannot_redirect_active_await(self):
        for mode in ("provider", "input finalizer"):
            with self.subTest(mode=mode):
                state = {"armed": False, "yielded": False}
                outcomes = []
                token = object()

                class Sent:
                    def __del__(self):
                        if state["armed"] and mode == "input finalizer":
                            attempt_send_ancestor_redirect(ns["leaf"].__code__, outcomes)

                class Awaitable:
                    def __await__(self):
                        return self

                    def __iter__(self):
                        return self

                    def __next__(self):
                        return self.send(None)

                    def send(self, value):
                        if not state["armed"] or state["yielded"]:
                            raise StopIteration(42)
                        state["yielded"] = True
                        if mode == "provider":
                            attempt_send_ancestor_redirect(ns["leaf"].__code__, outcomes)
                        return token

                ns = functions("def make_leaf():\n"
                               "    async def leaf():\n        value = Sent()\n"
                               "        return await receiver\n"
                               "    return leaf\n"
                               "async def parent():\n    return await leaf()\n",
                               Sent=Sent, receiver=Awaitable())
                ns["leaf"] = ns["make_leaf"]()
                if mode == "input finalizer":
                    code = ns["leaf"].__code__
                    words = _testinternalcapi.get_ir(code)
                    send = next(i for i, row in enumerate(words) if row[0] == "SEND")
                    self.assertEqual(words[send - 1][0], "LOAD_COMMON_CONSTANT")
                    # A public, valid SEND can send a mortal value on its
                    # first entry. Move its sole local owner into B+2 so its
                    # release occurs in SEND's PyValue_CLOSE(v), before the
                    # yielded output publication and target installation.
                    value = code.co_varnames.index("value")
                    words[send - 1] = ("LOAD_FAST_AND_CLEAR", words[send - 1][1], value)
                    changed = code.replace(co_code=encoded(words),
                                           co_exceptiontable=code.co_exceptiontable)
                    # MAKE_FUNCTION gives the modified leaf a real version
                    # so private nomination tests its suspension coverage.
                    factory = ns["make_leaf"].__code__
                    constants = tuple(changed if value is code else value
                                      for value in factory.co_consts)
                    ns["leaf"] = types.FunctionType(
                        factory.replace(co_consts=constants), ns)()
                    self.assertIs(ns["leaf"].__code__, changed)
                self.warm(ns["parent"])
                state["armed"] = True
                coroutine = ns["parent"]()
                try:
                    self.assertIs(coroutine.send(None), token)
                    self.assertEqual(len(outcomes), 1)
                    rows = _testinternalcapi.get_ir(ns["leaf"].__code__)
                    self.assertTrue(all(isinstance(site, int) and
                                        rows[site][0] == "SEND" and result == "rejected"
                                        for site, result in outcomes))
                    self.assertEqual(finish(coroutine), 42)
                finally:
                    state["armed"] = False
                    coroutine.close()
                self.assertEqual(check_gc(), [])

    def test_retirement_finalizer_enables_completion_observation(self):
        monitoring = sys.monitoring
        tool = 5
        state = {"armed": False, "armed_deletes": 0}
        observed = []

        def observer(code, offset, exception):
            self.assertIs(code, parent.__code__)
            self.assertIs(type(exception), StopIteration)
            observed.append(exception.value)

        class LastLocal:
            def __del__(self):
                if state["armed"]:
                    state["armed_deletes"] += 1
                    monitoring.set_local_events(
                        tool, parent.__code__, monitoring.events.STOP_ITERATION)

        namespace = {"LastLocal": LastLocal}
        exec("async def leaf():\n"
             "    last = LastLocal()\n"
             "    return 42\n"
             "async def parent():\n"
             "    return await leaf()\n", namespace)
        parent = namespace["parent"]

        def finish():
            coroutine = parent()
            try:
                with self.assertRaises(StopIteration) as stopped:
                    coroutine.send(None)
                self.assertEqual(stopped.exception.value, 42)
            finally:
                coroutine.close()

        monitoring.use_tool_id(tool, "private await completion")
        monitoring.register_callback(
            tool, monitoring.events.STOP_ITERATION, observer)
        try:
            for _ in range(100):
                finish()
            self.assertEqual(observed, [])
            self.assertIn(ACTIVE, handlers(parent))
            state["armed"] = True
            finish()
            self.assertEqual(state["armed_deletes"], 1)
            self.assertEqual(observed, [42])
        finally:
            state["armed"] = False
            monitoring.set_local_events(tool, parent.__code__, 0)
            monitoring.register_callback(
                tool, monitoring.events.STOP_ITERATION, None)
            monitoring.free_tool_id(tool)
        gc.collect()


if __name__ == "__main__":
    unittest.main()
