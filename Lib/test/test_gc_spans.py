"""Ownership and lifecycle controls for the integrated coroutine storage slice."""

import gc
import sys
import sysconfig
import threading
import unittest
import weakref

from test import support
from test.support import import_helper, threading_helper
from test.support.script_helper import assert_python_failure, assert_python_ok

capi = import_helper.import_module('_testinternalcapi')
DEBUG = bool(sysconfig.get_config_var('Py_DEBUG'))


class Pause:
    def __await__(self):
        yield 'pause'


async def sample(payload=None):
    await Pause()
    return payload


class Payload:
    pass


QUARANTINE = '''
import gc
import _testinternalcapi as capi
assert capi.gc_verify_mode() == (2, 0), capi.gc_verify_mode()
assert capi.gc_get_stress() == 0
gc.disable()
async def seed():
    return 1
coro = seed()
assert capi.gc_span_owned(coro)
coro.close()
address = capi.gc_span_quarantine_test(0)
assert capi.gc_span_address_state(address) == 3
for _ in range(17):
    gc.collect()
assert capi.gc_span_address_state(address) != 3
address = capi.gc_span_quarantine_test(1)
assert capi.gc_span_address_state(address) != 3
assert capi.gc_span_failure()[0] == 6
stats = capi.gc_root_stats()['total']
assert stats['collections'] > 0 and stats['fallbacks'] == 0, stats
print('span quarantine and OOM passed')
'''

BAD_BOUNDARY = '''
import _testinternalcapi as capi
async def seed():
    return 1
coro = seed()
assert capi.gc_span_owned(coro)
capi.gc_span_invalid_test(coro, False)
'''

BAD_GUARD = '''
import _testinternalcapi as capi
async def seed():
    return 1
coro = seed()
assert capi.gc_span_owned(coro)
capi.gc_span_invalid_test(coro, True)
'''


@unittest.skipUnless(sysconfig.get_config_var('WITH_MIMALLOC'),
                     'integrated storage requires mimalloc')
class CoroutineSpanTests(unittest.TestCase):
    def setUp(self):
        support.gc_collect()
        enabled = gc.isenabled()
        gc.disable()
        if enabled:
            self.addCleanup(gc.enable)

    def coro(self, payload=None):
        coro = sample(payload)
        self.addCleanup(coro.close)
        self.assertTrue(capi.gc_span_owned(coro))
        return coro

    def test_create_suspend_complete(self):
        payload = Payload()
        coro = self.coro(payload)
        gc.collect()
        self.assertEqual(coro.send(None), 'pause')
        gc.collect()
        with self.assertRaises(StopIteration) as stopped:
            coro.send(None)
        self.assertIs(stopped.exception.value, payload)
        gc.collect()
        self.assertTrue(capi.gc_span_owned(coro))

    def test_c_api_call_constructor(self):
        payload = Payload()
        reference = weakref.ref(payload)

        async def noarg(value=payload):
            await Pause()
            return value

        coro = capi.gc_span_coro_from_function(noarg)
        self.addCleanup(coro.close)
        self.assertTrue(capi.gc_span_owned(coro))
        del payload, noarg
        support.gc_collect()
        self.assertIsNotNone(reference())
        self.assertEqual(coro.send(None), 'pause')
        gc.collect()
        with self.assertRaises(StopIteration) as stopped:
            coro.send(None)
        self.assertIs(stopped.exception.value, reference())

        async def required(value):
            return value

        with self.assertRaises(TypeError):
            capi.gc_span_coro_from_function(required)
        with self.assertRaises(TypeError):
            capi.gc_span_coro_from_function(lambda: None)

    def test_interior_lookup_and_population(self):
        coro = self.coro()
        address = id(coro)
        self.assertEqual(capi.gc_live_lookup(address, False), address)
        self.assertEqual(capi.gc_live_lookup(address + 16, True), address)
        self.assertEqual(capi.gc_live_lookup(address + 16, False), 0)
        self.assertIn(coro, gc.get_objects())
        for probe in capi.gc_segment_probes(coro):
            self.assertEqual(capi.gc_live_lookup(probe, True), 0)
        stats = capi.gc_span_stats()
        self.assertGreater(stats['initialized_slots'], 0)
        self.assertGreater(stats['occupied_stride_bytes'], stats['occupied_raw_bytes'])
        self.assertEqual(stats['backing_slack'],
                         stats['backing_bytes'] - stats['occupied_raw_bytes'])

    def test_unpublished_and_freed_boundaries(self):
        self.coro()
        capi.gc_span_storage_test()

    def test_backend_realloc_and_failure(self):
        self.coro()
        capi.gc_span_realloc_test()

    @unittest.skipUnless(DEBUG, 'actual constructor-prefix fault is debug-only')
    def test_failed_mark_clears_real_constructor_prefix(self):
        live = self.coro(Payload())
        self.assertFalse(gc.isenabled())
        capi.gc_span_partial_failure()
        self.assertFalse(gc.isenabled())
        receipt = capi.gc_span_failure()
        self.assertEqual(receipt[0], 5)
        self.assertGreater(receipt[1], 0)
        self.assertGreater(receipt[2], 0)
        self.assertEqual(receipt[4:], (0, 0, 0))
        gc.collect()
        self.assertEqual(live.send(None), 'pause')

    @unittest.skipUnless(DEBUG, 'one-shot allocation fault is debug-only')
    def test_declined_reservation_is_gc_visible(self):
        self.coro()
        capi.gc_span_set_fault(1)
        try:
            coro = sample()
            self.addCleanup(coro.close)
            self.assertFalse(capi.gc_span_owned(coro))
            self.assertEqual(capi.gc_live_lookup(id(coro), False), id(coro))
            self.assertIn(coro, gc.get_objects())
            self.assertEqual(capi.gc_span_failure()[0], 1)
        finally:
            capi.gc_span_set_fault(0)

    def test_large_frame_declines_to_visible_heap(self):
        namespace = {'Pause': Pause}
        source = 'async def large(x):\n'
        source += ''.join(f'    v{i} = x + {i}\n' for i in range(600))
        source += '    await Pause()\n    return ('
        source += ','.join(f'v{i}' for i in range(600)) + ')\n'
        exec(source, namespace)
        coro = namespace['large'](10)
        self.addCleanup(coro.close)
        self.assertGreater(sys.getsizeof(coro), 4096)
        self.assertFalse(capi.gc_span_owned(coro))
        self.assertEqual(capi.gc_live_lookup(id(coro), False), id(coro))
        self.assertEqual(coro.send(None), 'pause')
        gc.collect()
        with self.assertRaises(StopIteration) as stopped:
            coro.send(None)
        self.assertEqual(stopped.exception.value, tuple(range(10, 610)))

    def test_custom_wrapper_declines_and_forwards_old_free(self):
        ready = threading.Event()
        release = threading.Event()
        handoff = []
        errors = []

        def producer():
            try:
                old = sample()
                try:
                    self.assertTrue(capi.gc_span_owned(old))
                    # Main receives no referent or unencoded payload address.
                    handoff.append((weakref.ref(old),
                                    id(old) ^ 0x9e3779b97f4a7c15))
                    ready.set()
                    if not release.wait(support.SHORT_TIMEOUT):
                        raise AssertionError('wrapper did not release producer')
                finally:
                    old.close()
            except BaseException:
                import traceback
                errors.append(traceback.format_exc())
            finally:
                ready.set()

        thread = threading.Thread(target=producer)
        thread.start()

        def callback():
            release.set()
            threading_helper.join_thread(thread)
            self.assertEqual(errors, [])
            # The producer's actual C stack has ended. The main opaque
            # allocator frame has only an encoded key and a weak reference.
            support.gc_collect()
            self.assertIsNone(reference())
            new = sample()
            self.assertFalse(capi.gc_span_owned(new))
            self.assertEqual(capi.gc_live_lookup(id(new), False), id(new))
            return new

        try:
            self.assertTrue(ready.wait(support.SHORT_TIMEOUT), 'producer not ready')
            self.assertEqual(errors, [])
            self.assertEqual(len(handoff), 1)
            reference, encoded = handoff.pop()
            coro, target_frees = capi.gc_span_with_counting_allocator(callback, encoded)
            self.addCleanup(coro.close)
            self.assertEqual(target_frees, 1, 'published sweep did not forward old free')
            self.assertFalse(capi.gc_span_owned(coro))
            self.coro()
        finally:
            release.set()
            threading_helper.join_thread(thread)
        self.assertEqual(errors, [])

    def test_public_unpublished_free_under_wrapper(self):
        capi.gc_span_public_free_test()
        self.coro()

    def test_wrapper_restores_after_exception(self):
        class Expected(Exception):
            pass

        def callback():
            raise Expected

        with self.assertRaises(Expected):
            capi.gc_span_with_allocator(callback)
        self.coro()

    def test_noncohort_families_keep_ordinary_storage(self):
        def generator():
            yield None

        gen = generator()
        self.addCleanup(gen.close)
        for object in (gen, [], (), Payload()):
            self.assertFalse(capi.gc_span_owned(object))

    def test_collection_callback_cannot_inherit_typed_route(self):
        self.assertFalse(gc.isenabled())
        observed = []

        def callback(phase, info):
            if phase == 'start':
                observed.append(capi.gc_span_raw_route())

        gc.callbacks.append(callback)
        try:
            # Exercise the real collect_pass with the scoped state of a
            # typed caller. Callback allocations must see the reset state;
            # the C witness also checks restoration after collection.
            capi.gc_span_collect_with_route()
        finally:
            gc.callbacks.remove(callback)
        self.assertFalse(gc.isenabled())
        self.assertTrue(observed)
        self.assertEqual(observed, [False] * len(observed))

    def test_origin_tracking(self):
        previous = sys.get_coroutine_origin_tracking_depth()
        try:
            sys.set_coroutine_origin_tracking_depth(2)
            coro = self.coro()
            self.assertTrue(coro.cr_origin)
            gc.collect()
            self.assertEqual(coro.send(None), 'pause')
        finally:
            sys.set_coroutine_origin_tracking_depth(previous)

    def test_escaped_frame_preserves_payload(self):
        def make_frame():
            payload = Payload()
            coro = sample(payload)
            self.assertTrue(capi.gc_span_owned(coro))
            coro.send(None)
            return coro.cr_frame, weakref.ref(payload)

        frame, reference = make_frame()
        support.gc_collect()
        self.assertIs(frame.f_locals['payload'], reference())
        self.assertIsNotNone(reference())

    def test_weakref_and_finalizer_resurrection(self):
        resurrected = []

        async def body(holder):
            try:
                await Pause()
            finally:
                resurrected.append(holder[0])

        def make_cycle():
            holder = []
            coro = body(holder)
            holder.append(coro)
            self.assertTrue(capi.gc_span_owned(coro))
            coro.send(None)
            return id(coro), weakref.ref(coro)

        address, reference = make_cycle()
        support.gc_collect()
        self.assertEqual(len(resurrected), 1)
        self.assertEqual(id(resurrected[0]), address)
        self.assertTrue(capi.gc_span_owned(resurrected[0]))
        self.assertIsNone(resurrected[0].cr_frame)
        resurrected.clear()
        support.gc_collect()
        self.assertIsNone(reference())

    def test_thread_backing_abandonment(self):
        shared = []
        witnessed = []

        def worker():
            before = capi.gc_span_stats()['backing_allocations']
            shared.extend(sample(i) for i in range(2048))
            witnessed.append(capi.gc_span_stats()['backing_allocations'] - before)

        thread = threading.Thread(target=worker)
        thread.start()
        thread.join()
        self.assertEqual(len(shared), 2048)
        if DEBUG:
            self.assertGreater(witnessed[0], 0, 'worker created no backing witness')
        gc.collect()
        for coro in shared:
            self.assertTrue(capi.gc_span_owned(coro))
            self.assertEqual(coro.send(None), 'pause')
            coro.close()
        references = [weakref.ref(coro) for coro in shared]
        del coro
        shared.clear()
        support.gc_collect()
        self.assertTrue(all(reference() is None for reference in references))

    def test_trace_observer(self):
        seen = []

        def trace(frame, event, arg):
            if frame.f_code is sample.__code__:
                seen.append(event)
            return trace

        previous = sys.gettrace()
        try:
            sys.settrace(trace)
            coro = self.coro()
            self.assertEqual(coro.send(None), 'pause')
            gc.collect()
            with self.assertRaises(StopIteration):
                coro.send(None)
        finally:
            sys.settrace(previous)
        self.assertIn('call', seen)
        self.assertIn('return', seen)

    @unittest.skipUnless(DEBUG, 'quarantine requires Py_DEBUG')
    def test_quarantine_release_and_oom(self):
        _, out, _ = assert_python_ok(
            '-c', QUARANTINE, __isolated=False,
            PYTHON_GCVERIFY='kill', PYTHON_GCSTRESS='', PYTHONHASHSEED='0')
        self.assertIn(b'span quarantine and OOM passed', out)

    def test_invalid_boundary_fails_before_mimalloc(self):
        _, _, error = assert_python_failure(
            '-c', BAD_BOUNDARY, __isolated=False,
            PYTHON_GCVERIFY='', PYTHON_GCSTRESS='', PYTHONHASHSEED='0')
        self.assertIn(b'invalid coroutine span storage address', error)

    @unittest.skipUnless(DEBUG, 'slot guard checking requires Py_DEBUG')
    def test_raw_slot_guard(self):
        _, _, error = assert_python_failure(
            '-c', BAD_GUARD, __isolated=False,
            PYTHON_GCVERIFY='', PYTHON_GCSTRESS='', PYTHONHASHSEED='0')
        self.assertIn(b'coroutine span slot redzone overwritten', error)


if __name__ == '__main__':
    unittest.main()
