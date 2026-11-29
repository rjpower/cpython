"""Writes to a frame's locals through f_locals: a waiting frame parks the old
owner until its next poll or its retirement and is marked disturbed; a
suspended or finished frame releases the old value at once."""

import gc
import sys
import threading
import unittest
import weakref

from test.support import threading_helper

_testinternalcapi = __import__("_testinternalcapi")


class Payload:
    def __init__(self, tag):
        self.tag = tag


def frame_of(code, frame):
    while frame is not None and frame.f_code is not code:
        frame = frame.f_back
    return frame


class WaitingFrameTests(unittest.TestCase):
    def test_callee_write_parks_until_the_caller_retires(self):
        for keep_frame in (False, True):
            with self.subTest(keep_frame=keep_frame):
                seen = {}
                kept = []

                def callee():
                    frame = sys._getframe(1)
                    _testinternalcapi.iframe_take_disturbed(frame)
                    frame.f_locals["x"] = "new"
                    seen["disturbed"] = _testinternalcapi.iframe_take_disturbed(frame)
                    # Only the parked list holds the old value now
                    seen["alive"] = seen["ref"]() is not None
                    if keep_frame:
                        kept.append(frame)

                def caller():
                    x = Payload("old")
                    seen["ref"] = weakref.ref(x)
                    callee()
                    return x

                self.assertEqual(caller(), "new")
                self.assertTrue(seen["disturbed"])
                self.assertTrue(seen["alive"])
                # Closed at retire, with or without a frame object outliving it
                self.assertIsNone(seen["ref"]())
                self.assertEqual(len(kept), keep_frame)

    def test_own_c_call_write_parks(self):
        # The old value is parked while the frame's own C call runs on (the
        # probe reads it after the write), and goes at the frame's next poll
        seen = {}

        class Probe(dict):
            def __getitem__(self, key):
                if key == "probe":
                    seen["alive"] = seen["ref"]() is not None
                return "new"

        def run():
            x = Payload("old")
            seen["ref"] = weakref.ref(x)
            frame = sys._getframe()
            _testinternalcapi.iframe_take_disturbed(frame)
            frame.f_locals.update(Probe(x=None, probe=None))
            seen["disturbed"] = _testinternalcapi.iframe_take_disturbed(frame)
            return x

        self.assertEqual(run(), "new")
        self.assertTrue(seen["alive"])
        self.assertTrue(seen["disturbed"])
        self.assertIsNone(seen["ref"]())

    def test_every_proxy_writer_parks(self):
        writers = {
            "setitem": lambda proxy: proxy.__setitem__("x", "new"),
            "update": lambda proxy: proxy.update({"x": "new"}),
            "ior": lambda proxy: proxy.__ior__({"x": "new"}),
            "exec": lambda proxy: exec("x = 'new'", {}, proxy),
        }
        for name, write in writers.items():
            with self.subTest(writer=name):
                seen = {}

                def callee():
                    frame = sys._getframe(1)
                    _testinternalcapi.iframe_take_disturbed(frame)
                    write(frame.f_locals)
                    seen["alive"] = seen["ref"]() is not None
                    seen["disturbed"] = _testinternalcapi.iframe_take_disturbed(frame)

                def caller():
                    x = Payload("old")
                    seen["ref"] = weakref.ref(x)
                    callee()
                    return x

                self.assertEqual(caller(), "new")
                self.assertTrue(seen["alive"])
                self.assertTrue(seen["disturbed"])
                self.assertIsNone(seen["ref"]())

    def test_setdefault_binds_an_unbound_local(self):
        seen = {}

        def callee():
            frame = sys._getframe(1)
            _testinternalcapi.iframe_take_disturbed(frame)
            frame.f_locals.setdefault("y", "new")
            seen["disturbed"] = _testinternalcapi.iframe_take_disturbed(frame)

        def caller():
            callee()
            return y
            y = None

        self.assertEqual(caller(), "new")
        self.assertTrue(seen["disturbed"])

    def test_in_flight_operand_survives_a_rebinding(self):
        # a + b: a's __add__ rebinds a and declines, so the reflected
        # operation runs with the operand the addition read
        class Left(Payload):
            def __add__(self, other):
                sys._getframe(1).f_locals["a"] = None
                return NotImplemented

        class Right:
            def __radd__(self, other):
                return other.tag

        def add():
            a = Left("left")
            b = Right()
            result = a + b
            return result, a

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 10):
            self.assertEqual(add(), ("left", None))

    def test_unchanged_and_inline_writes(self):
        seen = {}

        def callee():
            frame = sys._getframe(1)
            _testinternalcapi.iframe_take_disturbed(frame)
            frame.f_locals["same"] = frame.f_locals["same"]
            seen["same"] = _testinternalcapi.iframe_take_disturbed(frame)
            frame.f_locals["number"] = 7
            seen["number"] = _testinternalcapi.iframe_take_disturbed(frame)

        def caller():
            same = Payload("same")
            number = 5
            callee()
            return same.tag, number

        self.assertEqual(caller(), ("same", 7))
        self.assertFalse(seen["same"])
        self.assertTrue(seen["number"])

    def test_delete_through_the_proxy(self):
        seen = {}

        def callee():
            frame = sys._getframe(1)
            _testinternalcapi.iframe_take_disturbed(frame)
            proxy = frame.f_locals
            with self.assertRaises(ValueError):
                del proxy["x"]
            with self.assertRaises(ValueError):
                proxy.pop("x")
            proxy["extra"] = 1
            del proxy["extra"]
            self.assertNotIn("extra", proxy)
            seen["disturbed"] = _testinternalcapi.iframe_take_disturbed(frame)

        def caller():
            x = Payload("kept")
            callee()
            return x.tag

        self.assertEqual(caller(), "kept")
        self.assertFalse(seen["disturbed"])

    @threading_helper.requires_working_threading()
    def test_write_from_another_thread(self):
        started = threading.Event()
        written = threading.Event()
        results = {}

        def worker():
            x = Payload("old")
            results["ref"] = weakref.ref(x)
            started.set()
            written.wait()
            results["value"] = x

        thread = threading.Thread(target=worker)
        thread.start()
        try:
            self.assertTrue(started.wait(support_timeout()))
            frame = frame_of(worker.__code__, sys._current_frames()[thread.ident])
            self.assertIsNotNone(frame)
            _testinternalcapi.iframe_take_disturbed(frame)
            frame.f_locals["x"] = "new"
            self.assertIsNotNone(results["ref"]())
            self.assertTrue(_testinternalcapi.iframe_take_disturbed(frame))
            del frame
        finally:
            written.set()
            thread.join()
        self.assertEqual(results["value"], "new")
        self.assertIsNone(results["ref"]())

    def test_running_generator_parks(self):
        seen = {}

        def rebind(frame):
            _testinternalcapi.iframe_take_disturbed(frame)
            frame.f_locals["x"] = "new"
            seen["alive"] = seen["ref"]() is not None
            seen["disturbed"] = _testinternalcapi.iframe_take_disturbed(frame)

        def gen():
            x = Payload("old")
            seen["ref"] = weakref.ref(x)
            rebind(sys._getframe())
            yield x
            yield x

        g = gen()
        self.assertEqual(next(g), "new")
        self.assertTrue(seen["alive"])
        self.assertTrue(seen["disturbed"])
        self.assertEqual(next(g), "new")
        with self.assertRaises(StopIteration):
            next(g)
        self.assertIsNone(seen["ref"]())


class ParkedSetTests(unittest.TestCase):
    def test_parked_owners_are_not_a_python_object(self):
        # The collector sees each parked owner, but no container that a
        # caller could reach through gc.get_referents() and empty while the
        # frame's operation still reads the owner
        seen = {}

        def callee():
            frame = sys._getframe(1)
            frame.f_locals["x"] = "new"
            old = seen["ref"]()
            referents = gc.get_referents(frame)
            seen["lists"] = [r for r in referents if type(r) is list]
            seen["visited"] = any(r is old for r in referents)

        def caller():
            x = Payload("old")
            seen["ref"] = weakref.ref(x)
            callee()
            return x

        self.assertEqual(caller(), "new")
        self.assertEqual(seen["lists"], [])
        self.assertTrue(seen["visited"])

    def test_own_writes_in_a_loop_keep_a_bounded_set(self):
        # Each displaced owner is released at the frame's next poll: the loop
        # keeps at most the one its current word parked
        def run():
            x = Payload(0)
            frame = sys._getframe()
            refs = []
            for i in range(1, 100):
                refs.append(weakref.ref(x))
                frame.f_locals["x"] = Payload(i)
            return sum(r() is not None for r in refs), x.tag

        self.assertLessEqual(run()[0], 1)
        self.assertEqual(run()[1], 99)

    def test_rebinding_call_in_a_loop(self):
        # g(x) rebinds x while the call reads it in place, again and again
        # at the same word: every value a call read stays alive for its call
        def rebind(value):
            sys._getframe(1).f_locals["x"] = Payload(value.tag + 1)
            return value.tag

        def run():
            x = Payload(0)
            tags = []
            for _ in range(50):
                tags.append(rebind(x))
            return tags, x.tag

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 2):
            self.assertEqual(run(), (list(range(50)), 50))


class IdleFrameTests(unittest.TestCase):
    def test_suspended_generator_releases_at_once(self):
        refs = []

        def gen(x):
            y = Payload("y")
            refs.append(weakref.ref(y))
            yield
            yield x, y

        for started in (False, True):
            with self.subTest(started=started):
                refs.clear()
                first = Payload("x")
                x_ref = weakref.ref(first)
                g = gen(first)
                del first
                if started:
                    next(g)
                frame = g.gi_frame
                _testinternalcapi.iframe_take_disturbed(frame)
                frame.f_locals["x"] = "new x"
                self.assertIsNone(x_ref())
                if started:
                    frame.f_locals["y"] = "new y"
                    self.assertIsNone(refs[0]())
                self.assertFalse(_testinternalcapi.iframe_take_disturbed(frame))
                if not started:
                    next(g)
                    g.gi_frame.f_locals["y"] = "new y"
                self.assertEqual(next(g), ("new x", "new y"))

    def test_finished_frame_releases_at_once(self):
        def run():
            x = Payload("old")
            return sys._getframe(), weakref.ref(x)

        frame, ref = run()
        self.assertIsNotNone(ref())
        frame.f_locals["x"] = "new"
        self.assertIsNone(ref())
        self.assertFalse(_testinternalcapi.iframe_take_disturbed(frame))
        self.assertEqual(frame.f_locals["x"], "new")

    def test_finished_generator_frame_releases_at_once(self):
        def gen():
            x = Payload("old")
            yield weakref.ref(x)

        g = gen()
        frame = g.gi_frame
        ref = next(g)
        with self.assertRaises(StopIteration):
            next(g)
        self.assertIsNotNone(ref())
        frame.f_locals["x"] = "new"
        self.assertIsNone(ref())


def support_timeout():
    from test import support
    return support.SHORT_TIMEOUT


if __name__ == "__main__":
    unittest.main()
