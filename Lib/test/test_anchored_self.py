"""Ownership and exposure at a local receiver / exact method call boundary."""

import gc
from inspect import CO_VARARGS
import marshal
import sys
import types
import unittest
import weakref

import _testinternalcapi
from test.test_ir_admission import construct
from test.test_ir_transfer_admission import encoded


class AnchoredSelfTests(unittest.TestCase):
    def test_header_only_exact_successor_keeps_public_admission(self):
        def call(obj):
            return obj.identity()

        original = call.__code__
        words = _testinternalcapi.get_ir(original)
        site = next(i for i, word in enumerate(words) if word[0] == "CALL")
        self.assertEqual(words[site - 1][0], "LOAD_ATTR")
        _, destination, base, count, _ = words[site]
        self.assertEqual(count, 0)
        words[site] = ("CALL_PY_EXACT_ARGS", destination, base, count, 0)
        pinned = original.replace(co_code=encoded(words))
        for code in (pinned, construct(pinned), pinned.replace(),
                     marshal.loads(marshal.dumps(pinned))):
            self.assertEqual(code.co_fbinit, original.co_fbinit)
            self.assertEqual(_testinternalcapi.get_ir(code)[site], words[site])
        # Entry0 is only a shared header. The source guard proves the new
        # anchored helper refuses it before payload construction/read. Do not
        # execute the older pinned exact-CALL payload reader in this fixture.

    def test_readonly_return_self_and_nested_alias(self):
        class Receiver:
            def identity(self):
                return self

            def nested(self):
                other = self
                return other.identity()

        def call(obj):
            return obj.identity(), obj.nested()

        obj = Receiver()
        ref = weakref.ref(obj)
        for _ in range(100):
            first, second = call(obj)
            self.assertIs(first, obj)
            self.assertIs(second, obj)
        del first, second, obj
        self.assertIsNone(ref())

    def test_callback_replaces_caller_owner(self):
        callback = lambda: None

        class Receiver:
            def read(self):
                callback()
                return self

        def call(obj):
            result = obj.read()
            return result, obj

        obj = Receiver()
        for _ in range(100):
            call(obj)
        replacement = object()

        def replace():
            caller = sys._getframe(2)
            caller.f_locals["obj"] = replacement

        callback = replace
        result, current = call(obj)
        self.assertIs(result, obj)
        self.assertIs(current, replacement)

    def test_frame_exposure_survives_return_and_collection(self):
        class Receiver:
            def expose(self):
                return sys._getframe()

        def call(obj):
            return obj.expose()

        obj = Receiver()
        for _ in range(100):
            frame = call(obj)
            caller = frame.f_back
            frame.clear()
            caller.clear()
        ref = weakref.ref(obj)
        frame = call(obj)
        del obj
        gc.collect()
        self.assertIs(frame.f_locals["self"], ref())
        caller = frame.f_back
        frame.clear()
        caller.clear()
        self.assertIsNone(ref())

    def test_error_finally_releases_receiver(self):
        events = []

        class Receiver:
            def fail(self):
                try:
                    raise ValueError("receiver error")
                finally:
                    events.append(type(self))

        def call(obj):
            return obj.fail()

        obj = Receiver()
        ref = weakref.ref(obj)
        for _ in range(100):
            with self.assertRaisesRegex(ValueError, "receiver error"):
                call(obj)
        self.assertEqual(events, [Receiver] * 100)
        del obj
        gc.collect()
        self.assertIsNone(ref())

    def test_signature_and_parameter_writes_keep_ordinary_owners(self):
        class Receiver:
            def kwargs(self, **kwargs):
                return self, kwargs

            def args(self, *args):
                return self, args

            def keyword_only(self, *, flag=True):
                return self, flag

            def rebind(self):
                self = 42
                return self

            def delete(self):
                del self
                return 43

            def generate(self):
                yield self

            def cell(self):
                return lambda: self

        def call(obj):
            return (obj.kwargs(), obj.args(), obj.keyword_only(),
                    obj.rebind(), obj.delete(), obj.generate(), obj.cell())

        obj = Receiver()
        for _ in range(100):
            kwargs, args, keyword_only, rebound, deleted, gen, closure = call(obj)
            self.assertEqual(kwargs, (obj, {}))
            self.assertEqual(args, (obj, ()))
            self.assertEqual(keyword_only, (obj, True))
            self.assertEqual(rebound, 42)
            self.assertEqual(deleted, 43)
            self.assertIs(next(gen), obj)
            gen.close()
            self.assertIs(closure(), obj)

        # A public code-object constructor must recompute admission from flags.
        def identity(self):
            rest = None
            return self

        Receiver.public = types.FunctionType(identity.__code__.replace(
            co_flags=identity.__code__.co_flags | CO_VARARGS), globals())
        for _ in range(100):
            self.assertIs(obj.public(), obj)

    def test_observer_writes_self_before_use(self):
        class Receiver:
            def identity(self):
                return self

        def call(obj):
            return obj.identity()

        original, replacement = Receiver(), Receiver()
        for _ in range(100):
            self.assertIs(call(original), original)

        def trace(frame, event, arg):
            if event == "call" and frame.f_code is Receiver.identity.__code__:
                frame.f_locals["self"] = replacement
            return trace

        old = sys.gettrace()
        sys.settrace(trace)
        try:
            self.assertIs(call(original), replacement)
        finally:
            sys.settrace(old)


if __name__ == "__main__":
    unittest.main()
