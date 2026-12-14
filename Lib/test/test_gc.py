import unittest
import unittest.mock
from test import support
from test.support import (verbose, refcount_test,
                          cpython_only, requires_subprocess,
                          requires_gil_enabled,
                          Py_GIL_DISABLED)
from test.support.import_helper import import_module
from test.support.os_helper import temp_dir, TESTFN, unlink
from test.support.script_helper import assert_python_ok, make_script
from test.support import threading_helper, gc_threshold

import gc
import sys
import textwrap
import threading
import time
import weakref

try:
    import _testcapi
    from _testcapi import with_tp_del
    from _testcapi import ContainerNoGC
except ImportError:
    _testcapi = None
    def with_tp_del(cls):
        class C(object):
            def __new__(cls, *args, **kwargs):
                raise unittest.SkipTest('requires _testcapi.with_tp_del')
        return C
    ContainerNoGC = None

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None

### Support code
###############################################################################

# Bug 1055820 has several tests of longstanding bugs involving weakrefs and
# cyclic gc.

# An instance of C1055820 has a self-loop, so becomes cyclic trash when
# unreachable.
class C1055820(object):
    def __init__(self, i):
        self.i = i
        self.loop = self

class GC_Detector(object):
    # Create an instance I.  Then gc hasn't happened again so long as
    # I.gc_happened is false.

    def __init__(self):
        self.gc_happened = False

        def it_happened(ignored):
            self.gc_happened = True

        # Create a piece of cyclic trash that triggers it_happened when
        # gc collects it.
        self.wr = weakref.ref(C1055820(666), it_happened)

@with_tp_del
class Uncollectable(object):
    """Create a reference cycle with multiple __del__ methods.

    An object in a reference cycle will never have zero references,
    and so must be garbage collected.  If one or more objects in the
    cycle have __del__ methods, the gc refuses to guess an order,
    and leaves the cycle uncollected."""
    def __init__(self, partner=None):
        if partner is None:
            self.partner = Uncollectable(partner=self)
        else:
            self.partner = partner
    def __tp_del__(self):
        pass


### Tests
###############################################################################

class GCTests(unittest.TestCase):
    def test_list(self):
        l = []
        l.append(l)
        gc.collect()
        del l
        self.assertEqual(gc.collect(), 1)

    def test_dict(self):
        d = {}
        d[1] = d
        gc.collect()
        del d
        self.assertEqual(gc.collect(), 1)

    def test_tuple(self):
        # since tuples are immutable we close the loop with a list
        l = []
        t = (l,)
        l.append(t)
        gc.collect()
        del t
        del l
        self.assertEqual(gc.collect(), 2)

    def test_class(self):
        class A:
            pass
        A.a = A
        gc.collect()
        del A
        self.assertNotEqual(gc.collect(), 0)

    def test_newstyleclass(self):
        class A(object):
            pass
        gc.collect()
        del A
        self.assertNotEqual(gc.collect(), 0)

    def test_instance(self):
        class A:
            pass
        a = A()
        a.a = a
        gc.collect()
        del a
        self.assertNotEqual(gc.collect(), 0)

    def test_newinstance(self):
        class A(object):
            pass
        a = A()
        a.a = a
        gc.collect()
        del a
        self.assertNotEqual(gc.collect(), 0)
        class B(list):
            pass
        class C(B, A):
            pass
        a = C()
        a.a = a
        gc.collect()
        del a
        self.assertNotEqual(gc.collect(), 0)
        del B, C
        self.assertNotEqual(gc.collect(), 0)
        A.a = A()
        del A
        self.assertNotEqual(gc.collect(), 0)
        self.assertEqual(gc.collect(), 0)

    def test_method(self):
        # Tricky: self.__init__ is a bound method, it references the instance.
        class A:
            def __init__(self):
                self.init = self.__init__
        a = A()
        gc.collect()
        del a
        self.assertNotEqual(gc.collect(), 0)

    @cpython_only
    def test_legacy_finalizer(self):
        # A() is uncollectable if it is part of a cycle, make sure it shows up
        # in gc.garbage.
        @with_tp_del
        class A:
            def __tp_del__(self): pass
        class B:
            pass
        a = A()
        a.a = a
        id_a = id(a)
        b = B()
        b.b = b
        gc.collect()
        del a
        del b
        self.assertNotEqual(gc.collect(), 0)
        for obj in gc.garbage:
            if id(obj) == id_a:
                del obj.a
                break
        else:
            self.fail("didn't find obj in garbage (finalizer)")
        gc.garbage.remove(obj)

    @cpython_only
    def test_legacy_finalizer_newclass(self):
        # A() is uncollectable if it is part of a cycle, make sure it shows up
        # in gc.garbage.
        @with_tp_del
        class A(object):
            def __tp_del__(self): pass
        class B(object):
            pass
        a = A()
        a.a = a
        id_a = id(a)
        b = B()
        b.b = b
        gc.collect()
        del a
        del b
        self.assertNotEqual(gc.collect(), 0)
        for obj in gc.garbage:
            if id(obj) == id_a:
                del obj.a
                break
        else:
            self.fail("didn't find obj in garbage (finalizer)")
        gc.garbage.remove(obj)

    def test_function(self):
        # Tricky: f -> d -> f, code should call d.clear() after the exec to
        # break the cycle.
        d = {}
        exec("def f(): pass\n", d)
        gc.collect()
        del d
        # In the free-threaded build, the count returned by `gc.collect()`
        # is 3 because it includes f's code object.
        self.assertIn(gc.collect(), (2, 3))

    def test_function_tp_clear_leaves_consistent_state(self):
        # https://github.com/python/cpython/issues/91636
        code = """if 1:

        import gc
        import weakref

        class LateFin:
            __slots__ = ('ref',)

            def __del__(self):

                # 8. Now `latefin`'s finalizer is called. Here we
                #    obtain a reference to `func`, which is currently
                #    undergoing `tp_clear`.
                global func
                func = self.ref()

        class Cyclic(tuple):
            __slots__ = ()

            # 4. The finalizers of all garbage objects are called. In
            #    this case this is only us as `func` doesn't have a
            #    finalizer.
            def __del__(self):

                # 5. Create a weakref to `func` now. In previous
                #    versions of Python, this would avoid having it
                #    cleared by the garbage collector before calling
                #    the finalizers.  Now, weakrefs get cleared after
                #    calling finalizers.
                self[1].ref = weakref.ref(self[0])

                # 6. Drop the global reference to `latefin`. The only
                #    remaining reference is the one we have.
                global latefin
                del latefin

            # 7. Now `func` is `tp_clear`-ed. This drops the last
            #    reference to `Cyclic`, which gets `tp_dealloc`-ed.
            #    This drops the last reference to `latefin`.

        latefin = LateFin()
        def func():
            pass
        cyc = tuple.__new__(Cyclic, (func, latefin))

        # 1. Create a reference cycle of `cyc` and `func`.
        func.__module__ = cyc

        # 2. Make the cycle unreachable, but keep the global reference
        #    to `latefin` so that it isn't detected as garbage. This
        #    way its finalizer will not be called immediately.
        del func, cyc

        # 3. Invoke garbage collection,
        #    which will find `cyc` and `func` as garbage.
        gc.collect()

        # 9. Previously, this would crash because the weakref
        #    created in the finalizer revealed the function after
        #    `tp_clear` was called and `func_qualname`
        #    had been NULL-ed out by func_clear().  Now, we clear
        #    weakrefs to unreachable objects before calling `tp_clear`
        #    but after calling finalizers.
        print(f"{func=}")
        """
        rc, stdout, stderr = assert_python_ok("-c", code)
        self.assertEqual(rc, 0)
        # The `func` global is None because the weakref was cleared.
        self.assertRegex(stdout, rb"""\A\s*func=None""")
        self.assertFalse(stderr)

    def test_datetime_weakref_cycle(self):
        # https://github.com/python/cpython/issues/132413
        # If the weakref used by the datetime extension gets cleared by the GC (due to being
        # in an unreachable cycle) then datetime functions would crash (get_module_state()
        # was returning a NULL pointer).  This bug is fixed by clearing weakrefs without
        # callbacks *after* running finalizers.
        code = """if 1:
        import _datetime
        class C:
            def __del__(self):
                print('__del__ called')
                _datetime.timedelta(days=1)  # crash?

        l = [C()]
        l.append(l)
        """
        rc, stdout, stderr = assert_python_ok("-c", code)
        self.assertEqual(rc, 0)
        self.assertEqual(stdout.strip(), b'__del__ called')

    @refcount_test
    def test_frame(self):
        def f():
            frame = sys._getframe()
        gc.collect()
        f()
        self.assertEqual(gc.collect(), 1)

    @unittest.skipIf(support.Py_GC, "Py_GC collects all garbage, not only cycles")
    def test_saveall(self):
        # Verify that cyclic garbage like lists show up in gc.garbage if the
        # SAVEALL option is enabled.

        # First make sure we don't save away other stuff that just happens to
        # be waiting for collection.
        gc.collect()
        # if this fails, someone else created immortal trash
        self.assertEqual(gc.garbage, [])

        L = []
        L.append(L)
        id_L = id(L)

        debug = gc.get_debug()
        gc.set_debug(debug | gc.DEBUG_SAVEALL)
        del L
        gc.collect()
        gc.set_debug(debug)

        self.assertEqual(len(gc.garbage), 1)
        obj = gc.garbage.pop()
        self.assertEqual(id(obj), id_L)

    def test_del(self):
        # __del__ methods can trigger collection, make this to happen
        thresholds = gc.get_threshold()
        gc.enable()
        gc.set_threshold(1)

        class A:
            def __del__(self):
                dir(self)
        a = A()
        del a

        gc.disable()
        gc.set_threshold(*thresholds)

    def test_del_newclass(self):
        # __del__ methods can trigger collection, make this to happen
        thresholds = gc.get_threshold()
        gc.enable()
        gc.set_threshold(1)

        class A(object):
            def __del__(self):
                dir(self)
        a = A()
        del a

        gc.disable()
        gc.set_threshold(*thresholds)

    # The following two tests are fragile:
    # They precisely count the number of allocations,
    # which is highly implementation-dependent.
    # For example, disposed tuples are not freed, but reused.
    # To minimize variations, though, we first store the get_count() results
    # and check them at the end.
    @refcount_test
    @requires_gil_enabled('needs precise allocation counts')
    def test_get_count(self):
        class _Tracked:
            pass
        gc.collect()
        a, b, c = gc.get_count()
        x = _Tracked()
        d, e, f = gc.get_count()
        self.assertEqual((b, c), (0, 0))
        self.assertEqual((e, f), (0, 0))
        # This is less fragile than asserting that a equals 0.
        self.assertLess(a, 5)
        # Between the two calls to get_count(), at least one tracked object
        # was created.
        self.assertGreater(d, a)

    @refcount_test
    def test_collect_generations(self):
        gc.collect()
        # This object will "trickle" into generation N + 1 after
        # each call to collect(N)
        x = []
        gc.collect(0)
        # x is now in gen 1
        a, b, c = gc.get_count()
        gc.collect(1)
        # x is now in gen 2
        d, e, f = gc.get_count()
        gc.collect(2)
        # x is now in gen 3
        g, h, i = gc.get_count()
        # We don't check a, d, g since their exact values depends on
        # internal implementation details of the interpreter.
        self.assertEqual((b, c), (1, 0))
        self.assertEqual((e, f), (0, 1))
        self.assertEqual((h, i), (0, 0))

    def test_trashcan(self):
        class Ouch:
            n = 0
            def __del__(self):
                Ouch.n = Ouch.n + 1
                if Ouch.n % 17 == 0:
                    gc.collect()

        # "trashcan" is a hack to prevent stack overflow when deallocating
        # very deeply nested tuples etc.  It works in part by abusing the
        # type pointer and refcount fields, and that can yield horrible
        # problems when gc tries to traverse the structures.
        # If this test fails (as it does in 2.0, 2.1 and 2.2), it will
        # most likely die via segfault.

        # Note:  In 2.3 the possibility for compiling without cyclic gc was
        # removed, and that in turn allows the trashcan mechanism to work
        # via much simpler means (e.g., it never abuses the type pointer or
        # refcount fields anymore).  Since it's much less likely to cause a
        # problem now, the various constants in this expensive (we force a lot
        # of full collections) test are cut back from the 2.2 version.
        gc.enable()
        N = 150
        for count in range(2):
            t = []
            for i in range(N):
                t = [t, Ouch()]
            u = []
            for i in range(N):
                u = [u, Ouch()]
            v = {}
            for i in range(N):
                v = {1: v, 2: Ouch()}
        gc.disable()

    @threading_helper.requires_working_threading()
    def test_trashcan_threads(self):
        # Issue #13992: trashcan mechanism should be thread-safe
        NESTING = 60
        N_THREADS = 2

        def sleeper_gen():
            """A generator that releases the GIL when closed or dealloc'ed."""
            try:
                yield
            finally:
                time.sleep(0.000001)

        class C(list):
            # Appending to a list is atomic, which avoids the use of a lock.
            inits = []
            dels = []
            def __init__(self, alist):
                self[:] = alist
                C.inits.append(None)
            def __del__(self):
                # This __del__ is called by subtype_dealloc().
                C.dels.append(None)
                # `g` will release the GIL when garbage-collected.  This
                # helps assert subtype_dealloc's behaviour when threads
                # switch in the middle of it.
                g = sleeper_gen()
                next(g)
                # Now that __del__ is finished, subtype_dealloc will proceed
                # to call list_dealloc, which also uses the trashcan mechanism.

        def make_nested():
            """Create a sufficiently nested container object so that the
            trashcan mechanism is invoked when deallocating it."""
            x = C([])
            for i in range(NESTING):
                x = [C([x])]
            del x

        def run_thread():
            """Exercise make_nested() in a loop."""
            while not exit:
                make_nested()

        if support.Py_GC:
            # Reference counting finalizes these objects with the collector
            # disabled; the tracing collector finalizes only when it runs.
            gc.enable()
            self.addCleanup(gc.disable)
        old_switchinterval = sys.getswitchinterval()
        support.setswitchinterval(1e-5)
        try:
            exit = []
            threads = []
            for i in range(N_THREADS):
                t = threading.Thread(target=run_thread)
                threads.append(t)
            with threading_helper.start_threads(threads, lambda: exit.append(1)):
                time.sleep(1.0)
        finally:
            sys.setswitchinterval(old_switchinterval)
        gc.collect()
        self.assertEqual(len(C.inits), len(C.dels))

    def test_boom(self):
        class Boom:
            def __getattr__(self, someattribute):
                del self.attr
                raise AttributeError

        a = Boom()
        b = Boom()
        a.attr = b
        b.attr = a

        gc.collect()
        garbagelen = len(gc.garbage)
        del a, b
        # a<->b are in a trash cycle now.  Collection will invoke
        # Boom.__getattr__ (to see whether a and b have __del__ methods), and
        # __getattr__ deletes the internal "attr" attributes as a side effect.
        # That causes the trash cycle to get reclaimed via refcounts falling to
        # 0, thus mutating the trash graph as a side effect of merely asking
        # whether __del__ exists.  This used to (before 2.3b1) crash Python.
        # Now __getattr__ isn't called.
        self.assertEqual(gc.collect(), 2)
        self.assertEqual(len(gc.garbage), garbagelen)

    def test_boom2(self):
        class Boom2:
            def __init__(self):
                self.x = 0

            def __getattr__(self, someattribute):
                self.x += 1
                if self.x > 1:
                    del self.attr
                raise AttributeError

        a = Boom2()
        b = Boom2()
        a.attr = b
        b.attr = a

        gc.collect()
        garbagelen = len(gc.garbage)
        del a, b
        # Much like test_boom(), except that __getattr__ doesn't break the
        # cycle until the second time gc checks for __del__.  As of 2.3b1,
        # there isn't a second time, so this simply cleans up the trash cycle.
        # We expect a, b, a.__dict__ and b.__dict__ (4 objects) to get
        # reclaimed this way.
        self.assertEqual(gc.collect(), 2)
        self.assertEqual(len(gc.garbage), garbagelen)

    def test_get_referents(self):
        # Inline ints and floats are stored without an object, so they are
        # not referents (pyvalue.md section 1.13); use string objects.
        alist = ['a', 'c', 'e']
        got = gc.get_referents(alist)
        got.sort()
        self.assertEqual(got, alist)

        atuple = tuple(alist)
        got = gc.get_referents(atuple)
        got.sort()
        self.assertEqual(got, alist)

        # Unicode-keyed dicts do not traverse their keys, so use bytes keys.
        adict = {b'a': 'c', b'e': 'g'}
        expected = [b'a', b'e', 'c', 'g']
        got = gc.get_referents(adict)
        self.assertCountEqual(got, expected)

        got = gc.get_referents(['b', 'c'], {b'd': 'e'}, ('a', 'a', 'a'))
        self.assertCountEqual(got, ['a', 'a', 'a', 'b', 'c', b'd', 'e'])

        self.assertEqual(gc.get_referents(1, 'a', 4j), [])

    def test_is_tracked(self):
        # Atomic built-in types are not tracked, user-defined objects and
        # mutable containers are.
        # NOTE: types with special optimizations (e.g. tuple) have tests
        # in their own test files instead.
        self.assertFalse(gc.is_tracked(None))
        self.assertFalse(gc.is_tracked(1))
        self.assertFalse(gc.is_tracked(1.0))
        self.assertFalse(gc.is_tracked(1.0 + 5.0j))
        self.assertFalse(gc.is_tracked(True))
        self.assertFalse(gc.is_tracked(False))
        self.assertFalse(gc.is_tracked(b"a"))
        self.assertFalse(gc.is_tracked("a"))
        self.assertFalse(gc.is_tracked(bytearray(b"a")))
        self.assertFalse(gc.is_tracked(type))
        self.assertFalse(gc.is_tracked(int))
        self.assertFalse(gc.is_tracked(object))
        self.assertFalse(gc.is_tracked(object()))

        class UserClass:
            pass

        class UserInt(int):
            pass

        # Base class is object; no extra fields.
        class UserClassSlots:
            __slots__ = ()

        # Base class is fixed size larger than object; no extra fields.
        class UserFloatSlots(float):
            __slots__ = ()

        # Base class is variable size; no extra fields.
        class UserIntSlots(int):
            __slots__ = ()

        self.assertTrue(gc.is_tracked(gc))
        self.assertTrue(gc.is_tracked(UserClass))
        self.assertTrue(gc.is_tracked(UserClass()))
        self.assertTrue(gc.is_tracked(UserInt()))
        self.assertFalse(gc.is_tracked([]))
        self.assertTrue(gc.is_tracked([[]]))
        self.assertFalse(gc.is_tracked(set()))
        self.assertTrue(gc.is_tracked({UserClass()}))
        self.assertTrue(gc.is_tracked(UserClassSlots()))
        self.assertTrue(gc.is_tracked(UserFloatSlots()))
        self.assertTrue(gc.is_tracked(UserIntSlots()))

    def test_is_finalized(self):
        # Objects not tracked by the always gc return false
        self.assertFalse(gc.is_finalized(3))

        storage = []
        class Lazarus:
            def __del__(self):
                storage.append(self)

        lazarus = Lazarus()
        self.assertFalse(gc.is_finalized(lazarus))

        del lazarus
        gc.collect()

        lazarus = storage.pop()
        self.assertTrue(gc.is_finalized(lazarus))

    def test_bug1055820b(self):
        # Corresponds to temp2b.py in the bug report.

        ouch = []
        def callback(ignored):
            ouch[:] = [wr() for wr in WRs]

        Cs = [C1055820(i) for i in range(2)]
        WRs = [weakref.ref(c, callback) for c in Cs]
        c = None

        gc.collect()
        self.assertEqual(len(ouch), 0)
        # Make the two instances trash, and collect again.  The bug was that
        # the callback materialized a strong reference to an instance, but gc
        # cleared the instance's dict anyway.
        Cs = None
        gc.collect()
        self.assertEqual(len(ouch), 2)  # else the callbacks didn't run
        for x in ouch:
            # The weakref should be cleared before executing the callback.
            self.assertIsNone(x)

    def test_bug21435(self):
        # This is a poor test - its only virtue is that it happened to
        # segfault on Tim's Windows box before the patch for 21435 was
        # applied.  That's a nasty bug relying on specific pieces of cyclic
        # trash appearing in exactly the right order in finalize_garbage()'s
        # input list.
        # But there's no reliable way to force that order from Python code,
        # so over time chances are good this test won't really be testing much
        # of anything anymore.  Still, if it blows up, there's _some_
        # problem ;-)
        gc.collect()

        class A:
            pass

        class B:
            def __init__(self, x):
                self.x = x

            def __del__(self):
                self.attr = None

        def do_work():
            a = A()
            b = B(A())

            a.attr = b
            b.attr = a

        do_work()
        gc.collect() # this blows up (bad C pointer) when it fails

    @cpython_only
    @requires_subprocess()
    @unittest.skipIf(_testcapi is None, "requires _testcapi")
    def test_garbage_at_shutdown(self):
        import subprocess
        code = """if 1:
            import gc
            import _testcapi
            @_testcapi.with_tp_del
            class X:
                def __init__(self, name):
                    self.name = name
                def __repr__(self):
                    return "<X %%r>" %% self.name
                def __tp_del__(self):
                    pass

            x = X('first')
            x.x = x
            x.y = X('second')
            del x
            gc.set_debug(%s)
        """
        def run_command(code):
            p = subprocess.Popen([sys.executable, "-Wd", "-c", code],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE)
            stdout, stderr = p.communicate()
            p.stdout.close()
            p.stderr.close()
            self.assertEqual(p.returncode, 0)
            self.assertEqual(stdout, b"")
            return stderr

        stderr = run_command(code % "0")
        self.assertIn(b"ResourceWarning: gc: 2 uncollectable objects at "
                      b"shutdown; use", stderr)
        self.assertNotIn(b"<X 'first'>", stderr)
        one_line_re = b"gc: uncollectable <X 0x[0-9A-Fa-f]+>"
        expected_re = one_line_re + b"\r?\n" + one_line_re
        self.assertNotRegex(stderr, expected_re)
        # With DEBUG_UNCOLLECTABLE, the garbage list gets printed
        stderr = run_command(code % "gc.DEBUG_UNCOLLECTABLE")
        self.assertIn(b"ResourceWarning: gc: 2 uncollectable objects at "
                      b"shutdown", stderr)
        self.assertTrue(
            (b"[<X 'first'>, <X 'second'>]" in stderr) or
            (b"[<X 'second'>, <X 'first'>]" in stderr), stderr)
        # we expect two lines with uncollectable objects
        self.assertRegex(stderr, expected_re)
        # With DEBUG_SAVEALL, no additional message should get printed
        # (because gc.garbage also contains normally reclaimable cyclic
        # references, and its elements get printed at runtime anyway).
        stderr = run_command(code % "gc.DEBUG_SAVEALL")
        self.assertNotIn(b"uncollectable objects at shutdown", stderr)

    def test_gc_main_module_at_shutdown(self):
        # Create a reference cycle through the __main__ module and check
        # it gets collected at interpreter shutdown.
        code = """if 1:
            class C:
                def __del__(self):
                    print('__del__ called')
            l = [C()]
            l.append(l)
            """
        rc, out, err = assert_python_ok('-c', code)
        self.assertEqual(out.strip(), b'__del__ called')

    def test_gc_ordinary_module_at_shutdown(self):
        # Same as above, but with a non-__main__ module.
        with temp_dir() as script_dir:
            module = """if 1:
                class C:
                    def __del__(self):
                        print('__del__ called')
                l = [C()]
                l.append(l)
                """
            code = """if 1:
                import sys
                sys.path.insert(0, %r)
                import gctest
                """ % (script_dir,)
            make_script(script_dir, 'gctest', module)
            rc, out, err = assert_python_ok('-c', code)
            self.assertEqual(out.strip(), b'__del__ called')

    @unittest.skipIf(Py_GIL_DISABLED, "requires GC generations or increments")
    @unittest.skipIf(support.Py_GC, "Py_GC has one generation")
    def test_gc_debug_stats(self):
        # Checks that debug information is printed to stderr
        # when DEBUG_STATS is set.
        code = """if 1:
            import gc
            gc.set_debug(%s)
            gc.collect()
            """
        _, _, err = assert_python_ok("-c", code % "gc.DEBUG_STATS")
        self.assertRegex(err, b"gc: collecting generation [0-9]+")
        self.assertRegex(
            err,
            b"gc: objects in each generation: [0-9]+ [0-9]+ [0-9]+",
        )
        self.assertRegex(
            err, b"gc: objects in permanent generation: [0-9]+"
        )
        self.assertRegex(
            err,
            b"gc: done, .* unreachable, .* uncollectable, .* elapsed",
        )

        _, _, err = assert_python_ok("-c", code % "0")
        self.assertNotIn(b"elapsed", err)

    def test_global_del_SystemExit(self):
        code = """if 1:
            class ClassWithDel:
                def __del__(self):
                    print('__del__ called')
            a = ClassWithDel()
            a.link = a
            raise SystemExit(0)"""
        self.addCleanup(unlink, TESTFN)
        with open(TESTFN, 'w', encoding="utf-8") as script:
            script.write(code)
        rc, out, err = assert_python_ok(TESTFN)
        self.assertEqual(out.strip(), b'__del__ called')

    @unittest.skipIf(support.Py_GC, "Py_GC has one generation")
    def test_get_stats(self):
        stats = gc.get_stats()
        self.assertEqual(len(stats), 3)
        for st in stats:
            self.assertIsInstance(st, dict)
            self.assertEqual(
                set(st),
                {"collected", "collections", "uncollectable", "candidates", "duration"}
            )
            self.assertGreaterEqual(st["collected"], 0)
            self.assertGreaterEqual(st["collections"], 0)
            self.assertGreaterEqual(st["uncollectable"], 0)
            self.assertGreaterEqual(st["candidates"], 0)
            self.assertGreaterEqual(st["duration"], 0)
        # Check that collection counts are incremented correctly
        if gc.isenabled():
            self.addCleanup(gc.enable)
            gc.disable()
        old = gc.get_stats()
        gc.collect(0)
        new = gc.get_stats()
        self.assertEqual(new[0]["collections"], old[0]["collections"] + 1)
        self.assertEqual(new[1]["collections"], old[1]["collections"])
        self.assertEqual(new[2]["collections"], old[2]["collections"])
        self.assertGreater(new[0]["duration"], old[0]["duration"])
        self.assertEqual(new[1]["duration"], old[1]["duration"])
        self.assertEqual(new[2]["duration"], old[2]["duration"])
        for stat in ["collected", "uncollectable", "candidates"]:
            self.assertGreaterEqual(new[0][stat], old[0][stat])
            self.assertEqual(new[1][stat], old[1][stat])
            self.assertEqual(new[2][stat], old[2][stat])
        gc.collect(2)
        old, new = new, gc.get_stats()
        self.assertEqual(new[0]["collections"], old[0]["collections"])
        self.assertEqual(new[1]["collections"], old[1]["collections"])
        self.assertEqual(new[2]["collections"], old[2]["collections"] + 1)
        self.assertEqual(new[0]["duration"], old[0]["duration"])
        self.assertEqual(new[1]["duration"], old[1]["duration"])
        self.assertGreater(new[2]["duration"], old[2]["duration"])
        for stat in ["collected", "uncollectable", "candidates"]:
            self.assertEqual(new[0][stat], old[0][stat])
            self.assertEqual(new[1][stat], old[1][stat])
            self.assertGreaterEqual(new[2][stat], old[2][stat])

    @unittest.skipIf(support.Py_GC, "gc.freeze() does nothing under Py_GC")
    def test_freeze(self):
        gc.freeze()
        self.assertGreater(gc.get_freeze_count(), 0)
        gc.unfreeze()
        self.assertEqual(gc.get_freeze_count(), 0)

    def test_get_objects(self):
        gc.collect()
        l = []
        l.append(l)
        self.assertTrue(
                any(l is element for element in gc.get_objects())
        )

    @requires_gil_enabled('need generational GC')
    @unittest.skipIf(support.Py_GC, "Py_GC has one generation")
    def test_get_objects_generations(self):
        gc.collect()
        l = []
        l.append(l)
        self.assertTrue(
                any(l is element for element in gc.get_objects(generation=0))
        )
        self.assertFalse(
                any(l is element for element in gc.get_objects(generation=1))
        )
        self.assertFalse(
                any(l is element for element in gc.get_objects(generation=2))
        )
        gc.collect(generation=0)
        self.assertFalse(
                any(l is element for element in gc.get_objects(generation=0))
        )
        self.assertTrue(
                any(l is element for element in gc.get_objects(generation=1))
        )
        self.assertFalse(
                any(l is element for element in gc.get_objects(generation=2))
        )
        gc.collect(generation=1)
        self.assertFalse(
                any(l is element for element in gc.get_objects(generation=0))
        )
        self.assertFalse(
                any(l is element for element in gc.get_objects(generation=1))
        )
        self.assertTrue(
                any(l is element for element in gc.get_objects(generation=2))
        )
        gc.collect(generation=2)
        self.assertFalse(
                any(l is element for element in gc.get_objects(generation=0))
        )
        self.assertFalse(
                any(l is element for element in gc.get_objects(generation=1))
        )
        self.assertTrue(
                any(l is element for element in gc.get_objects(generation=2))
        )
        del l
        gc.collect()

    def test_get_objects_arguments(self):
        gc.collect()
        self.assertEqual(len(gc.get_objects()),
                         len(gc.get_objects(generation=None)))

        self.assertRaises(ValueError, gc.get_objects, 1000)
        self.assertRaises(ValueError, gc.get_objects, -1000)
        self.assertRaises(TypeError, gc.get_objects, "1")
        self.assertRaises(TypeError, gc.get_objects, 1.234)

    def test_resurrection_only_happens_once_per_object(self):
        class A:  # simple self-loop
            def __init__(self):
                self.me = self

        class Lazarus(A):
            resurrected = 0
            resurrected_instances = []

            def __del__(self):
                Lazarus.resurrected += 1
                Lazarus.resurrected_instances.append(self)

        gc.collect()
        gc.disable()

        # We start with 0 resurrections
        laz = Lazarus()
        self.assertEqual(Lazarus.resurrected, 0)

        # Deleting the instance and triggering a collection
        # resurrects the object
        del laz
        gc.collect()
        self.assertEqual(Lazarus.resurrected, 1)
        self.assertEqual(len(Lazarus.resurrected_instances), 1)

        # Clearing the references and forcing a collection
        # should not resurrect the object again.
        Lazarus.resurrected_instances.clear()
        self.assertEqual(Lazarus.resurrected, 1)
        gc.collect()
        self.assertEqual(Lazarus.resurrected, 1)

        gc.enable()

    def test_resurrection_is_transitive(self):
        class Cargo:
            def __init__(self):
                self.me = self

        class Lazarus:
            resurrected_instances = []

            def __del__(self):
                Lazarus.resurrected_instances.append(self)

        gc.collect()
        gc.disable()

        laz = Lazarus()
        cargo = Cargo()
        cargo_id = id(cargo)

        # Create a cycle between cargo and laz
        laz.cargo = cargo
        cargo.laz = laz

        # Drop the references, force a collection and check that
        # everything was resurrected.
        del laz, cargo
        gc.collect()
        self.assertEqual(len(Lazarus.resurrected_instances), 1)
        instance = Lazarus.resurrected_instances.pop()
        self.assertHasAttr(instance, "cargo")
        self.assertEqual(id(instance.cargo), cargo_id)

        gc.collect()
        gc.enable()

    @unittest.skipIf(support.Py_GC, "Py_GC collects all garbage, not only cycles")
    def test_resurrection_does_not_block_cleanup_of_other_objects(self):

        # When a finalizer resurrects objects, stats were reporting them as
        # having been collected.  This affected both collect()'s return
        # value and the dicts returned by get_stats().
        N = 100

        class A:  # simple self-loop
            def __init__(self):
                self.me = self

        class Z(A):  # resurrecting __del__
            def __del__(self):
                zs.append(self)

        zs = []

        def drop(cls, n=1):
            # A discarded result stays in its frame until the next discard
            # or the frame's end, so the instances are made in a frame that
            # ends
            for i in range(n):
                cls()

        def getstats():
            d = gc.get_stats()[-1]
            return d['collected'], d['uncollectable']

        gc.collect()
        gc.disable()

        # No problems if just collecting A() instances.
        oldc, oldnc = getstats()
        drop(A, N)
        t = gc.collect()
        c, nc = getstats()
        self.assertEqual(t, N) # instance objects
        self.assertEqual(c - oldc, N)
        self.assertEqual(nc - oldnc, 0)

        # But Z() is not actually collected.
        oldc, oldnc = c, nc
        drop(Z)
        # Nothing is collected - Z() is merely resurrected.
        t = gc.collect()
        c, nc = getstats()
        self.assertEqual(t, 0)
        self.assertEqual(c - oldc, 0)
        self.assertEqual(nc - oldnc, 0)

        # Z() should not prevent anything else from being collected.
        oldc, oldnc = c, nc
        drop(A, N)
        drop(Z)
        t = gc.collect()
        c, nc = getstats()
        self.assertEqual(t, N)
        self.assertEqual(c - oldc, N)
        self.assertEqual(nc - oldnc, 0)

        # The A() trash should have been reclaimed already but the
        # 2 copies of Z are still in zs (and the associated dicts).
        oldc, oldnc = c, nc
        zs.clear()
        t = gc.collect()
        c, nc = getstats()
        self.assertEqual(t, 2)
        self.assertEqual(c - oldc, 2)
        self.assertEqual(nc - oldnc, 0)

        gc.enable()

    @unittest.skipIf(ContainerNoGC is None,
                     'requires ContainerNoGC extension type')
    def test_trash_weakref_clear(self):
        # Test that trash weakrefs are properly cleared (bpo-38006).
        #
        # Structure we are creating:
        #
        #   Z <- Y <- A--+--> WZ -> C
        #             ^  |
        #             +--+
        # where:
        #   WZ is a weakref to Z with callback C
        #   Y doesn't implement tp_traverse
        #   A contains a reference to itself, Y and WZ
        #
        # A, Y, Z, WZ are all trash.  The GC doesn't know that Z is trash
        # because Y does not implement tp_traverse.  To show the bug, WZ needs
        # to live long enough so that Z is deallocated before it.  Then, if
        # gcmodule is buggy, when Z is being deallocated, C will run.
        #
        # To ensure WZ lives long enough, we put it in a second reference
        # cycle.  That trick only works due to the ordering of the GC prev/next
        # linked lists.  So, this test is a bit fragile.
        #
        # The bug reported in bpo-38006 is caused because the GC did not
        # clear WZ before starting the process of calling tp_clear on the
        # trash.  Normally, handle_weakrefs() would find the weakref via Z and
        # clear it.  However, since the GC cannot find Z, WR is not cleared and
        # it can execute during delete_garbage().  That can lead to disaster
        # since the callback might tinker with objects that have already had
        # tp_clear called on them (leaving them in possibly invalid states).

        callback = unittest.mock.Mock()

        class A:
            __slots__ = ['a', 'y', 'wz']

        class Z:
            pass

        # setup required object graph, as described above
        a = A()
        a.a = a
        a.y = ContainerNoGC(Z())
        a.wz = weakref.ref(a.y.value, callback)
        # create second cycle to keep WZ alive longer
        wr_cycle = [a.wz]
        wr_cycle.append(wr_cycle)
        # ensure trash unrelated to this test is gone
        gc.collect()
        gc.disable()
        # release references and create trash
        del a, wr_cycle
        gc.collect()
        # if called, it means there is a bug in the GC.  The weakref should be
        # cleared before Z dies.
        callback.assert_not_called()
        gc.enable()

    @cpython_only
    @unittest.skipIf(support.Py_GC, "Py_GC tracks every object whose type "
                     "has a traverse")
    def test_get_referents_on_capsule(self):
        # gh-124538: Calling gc.get_referents() on an untracked capsule must not crash.
        import _datetime
        import _socket
        untracked_capsule = _datetime.datetime_CAPI
        tracked_capsule = _socket.CAPI

        # For whoever sees this in the future: if this is failing
        # after making datetime's capsule tracked, that's fine -- this isn't something
        # users are relying on. Just find a different capsule that is untracked.
        self.assertFalse(gc.is_tracked(untracked_capsule))
        self.assertTrue(gc.is_tracked(tracked_capsule))

        self.assertEqual(len(gc.get_referents(untracked_capsule)), 0)
        gc.get_referents(tracked_capsule)

    @cpython_only
    def test_get_objects_during_gc(self):
        # gh-125859: Calling gc.get_objects() or gc.get_referrers() during a
        # collection should not crash.
        test = self
        collected = False

        class GetObjectsOnDel:
            def __del__(self):
                nonlocal collected
                collected = True
                objs = gc.get_objects()
                referrers = gc.get_referrers(self)
                if support.Py_GC:
                    # The finalizer runs after the collection, on a live
                    # object that both functions see.
                    return
                # NB: can't use "in" here because some objects override __eq__
                for obj in objs:
                    test.assertTrue(obj is not self)
                test.assertEqual(referrers, [])

        obj = GetObjectsOnDel()
        obj.cycle = obj
        del obj

        gc.collect()
        self.assertTrue(collected)

    def test_traverse_frozen_objects(self):
        # See GH-126312: Objects that were not frozen could traverse over
        # a frozen object on the free-threaded build, which would cause
        # a negative reference count.
        x = [1, 2, 3]
        gc.freeze()
        y = [x]
        y.append(y)
        del y
        gc.collect()
        gc.unfreeze()

    def test_deferred_refcount_frozen(self):
        # Also from GH-126312: objects that use deferred reference counting
        # weren't ignored if they were frozen. Unfortunately, it's pretty
        # difficult to come up with a case that triggers this.
        #
        # Calling gc.collect() while the garbage collector is frozen doesn't
        # trigger this normally, but it *does* if it's inside unittest for whatever
        # reason. We can't call unittest from inside a test, so it has to be
        # in a subprocess.
        source = textwrap.dedent("""
        import gc
        import unittest


        class Test(unittest.TestCase):
            def test_something(self):
                gc.freeze()
                gc.collect()
                gc.unfreeze()


        if __name__ == "__main__":
            unittest.main()
        """)
        assert_python_ok("-c", source)

    def test_do_not_cleanup_type_subclasses_before_finalization(self):
        #  See https://github.com/python/cpython/issues/135552
        # If we cleanup weakrefs for tp_subclasses before calling
        # the finalizer (__del__) then the line `fail = BaseNode.next.next`
        # should fail because we are trying to access a subclass
        # attribute. But subclass type cache was not properly invalidated.
        code = """
            class BaseNode:
                def __del__(self):
                    BaseNode.next = BaseNode.next.next
                    fail = BaseNode.next.next

            class Node(BaseNode):
                pass

            BaseNode.next = Node()
            BaseNode.next.next = Node()
        """
        # this test checks garbage collection while interp
        # finalization
        assert_python_ok("-c", textwrap.dedent(code))

        code_inside_function = textwrap.dedent(F"""
            def test():
                {textwrap.indent(code, '    ')}

            test()
        """)
        # this test checks regular garbage collection
        assert_python_ok("-c", code_inside_function)


    @unittest.skipUnless(Py_GIL_DISABLED, "requires free-threaded GC")
    @unittest.skipIf(_testinternalcapi is None, "requires _testinternalcapi")
    def test_tuple_untrack_counts(self):
        # This ensures that the free-threaded GC is counting untracked tuples
        # in the "long_lived_total" count.  This is required to avoid
        # performance issues from running the GC too frequently.  See
        # GH-142531 as an example.
        gc.collect()
        count = _testinternalcapi.get_long_lived_total()
        n = 20_000
        tuples = [(x,) for x in range(n)]
        gc.collect()
        new_count = _testinternalcapi.get_long_lived_total()
        self.assertFalse(gc.is_tracked(tuples[0]))
        # Use n // 2 just in case some other objects were collected.
        self.assertTrue(new_count - count > (n // 2))

    @requires_gil_enabled('need generational GC')
    @unittest.skipIf(support.Py_GC, "Py_GC has one generation")
    @unittest.skipIf(_testinternalcapi is None, "requires _testinternalcapi")
    def test_heap_size(self):
        class _Tracked:
            pass
        count = _testinternalcapi.get_tracked_heap_size()
        s = _Tracked()
        self.assertEqual(count + 1, _testinternalcapi.get_tracked_heap_size())
        del s
        self.assertEqual(count, _testinternalcapi.get_tracked_heap_size())

    @requires_gil_enabled('need generational GC')
    @unittest.skipIf(support.Py_GC, "Py_GC has one generation")
    def test_inline_instance_freelist_gen0_count(self):
        # Short-lived shaped inline-values instances popped from and pushed to
        # the inline_instances freelist must not leak gc.get_count()[0].
        class Point:
            def __init__(self, x, y, z):
                self.x = x
                self.y = y
                self.z = z

        # Warm up shape and freelist
        for _ in range(10):
            Point(1, 2, 3)
        gc.collect()
        before = gc.get_count()[0]
        for i in range(5000):
            Point(i, i + 1, i + 2)
        after = gc.get_count()[0]
        self.assertLess(after - before, 100)

    @requires_gil_enabled('tests _Py_NO_GC_HEAD dict untracking')
    @unittest.skipIf(support.Py_GC, "Py_GC has one generation")
    def test_dict_untrack_and_retrack_soundness(self):
        import pickle
        import weakref

        class Box:
            pass

        class DictSub(dict):
            pass

        # 1. Primitive combined dicts (str keys, int keys, tuple keys, empty) untrack on GC.
        d_str = {"a": 1, "b": "hi", "c": 3.5, "d": None, "e": True}
        d_int = {1: 2, 3: "ok", 4: 1.5}
        d_tup = {(1, 2): "v"}
        d_empty = {}
        d_sub = DictSub({"a": 1})
        gc.collect()
        gc.collect()
        self.assertFalse(gc.is_tracked(d_str))
        self.assertFalse(gc.is_tracked(d_int))
        self.assertFalse(gc.is_tracked(d_tup))
        self.assertFalse(gc.is_tracked(d_empty))
        self.assertTrue(gc.is_tracked(d_sub))

        # gc.get_referents, copy, pickle, fromkeys, |, |= on untracked primitive dicts.
        self.assertIn("hi", gc.get_referents(d_str))
        self.assertFalse(gc.is_tracked(d_str.copy()))
        self.assertEqual(pickle.loads(pickle.dumps(d_str)), d_str)
        fk = dict.fromkeys(["x", "y"], 0)
        gc.collect()
        self.assertFalse(gc.is_tracked(fk))
        merged = d_str | {"f": 99}
        self.assertEqual(merged["f"], 99)

        # 2. Nested mutable dict: inner untracks, outer MUST remain tracked so
        # later closing inner["back"] = outer is collected without leaking.
        inner = {"x": 1}
        outer = {"inner": inner}
        outer_ref = weakref.ref(Box())
        b = Box()
        outer["b"] = b
        del b
        outer2 = {"inner": inner}
        gc.collect()
        self.assertFalse(gc.is_tracked(inner))
        self.assertTrue(gc.is_tracked(outer2))
        marker = Box()
        mref = weakref.ref(marker)
        outer2["m"] = marker
        inner["back"] = outer2
        self.assertTrue(gc.is_tracked(inner))
        del inner, outer, outer2, marker
        gc.collect()
        self.assertIsNone(mref())

        # 3. Cross-generational safety: Gen-0 dict referencing a Gen-2 GC object
        # MUST NOT be untracked during a Gen-0 collection.
        gen2_list = []
        gc.collect()
        d_cross = {"ref": gen2_list}
        gc.collect(0)
        self.assertTrue(gc.is_tracked(d_cross))
        marker = Box()
        mref = weakref.ref(marker)
        gen2_list.append(d_cross)
        d_cross["m"] = marker
        del d_cross, gen2_list, marker
        gc.collect()
        self.assertIsNone(mref())

        # 4. C mutation paths re-track untracked dicts and break cycles cleanly.
        def check_cycle_reclaimed(mutate):
            d = {"a": 1, "b": "s"}
            m = Box()
            mref = weakref.ref(m)
            gc.collect()
            self.assertFalse(gc.is_tracked(d))
            mutate(d, m)
            self.assertTrue(gc.is_tracked(d))
            del d, m
            gc.collect()
            self.assertIsNone(mref())

        check_cycle_reclaimed(lambda d, m: d.__setitem__("a", [d, m]))
        check_cycle_reclaimed(lambda d, m: d.__setitem__("new", [d, m]))
        check_cycle_reclaimed(lambda d, m: d.setdefault("sd", [d, m]))
        check_cycle_reclaimed(lambda d, m: d.update({"u": [d, m]}))
        check_cycle_reclaimed(lambda d, m: d.__ior__({"ior": [d, m]}))

        # Empty-dict update fast-clone path must re-track when cloning GC values.
        de = {}
        gc.collect()
        self.assertFalse(gc.is_tracked(de))
        m = Box()
        mref = weakref.ref(m)
        de.update({"self": de, "m": m})
        self.assertTrue(gc.is_tracked(de))
        del de, m
        gc.collect()
        self.assertIsNone(mref())

        # GC-tracked key stored into untracked dict must re-track.
        dk = {}
        gc.collect()
        self.assertFalse(gc.is_tracked(dk))
        kobj = Box()
        kref = weakref.ref(kobj)
        kobj.back = dk
        dk[kobj] = 1
        self.assertTrue(gc.is_tracked(dk))
        del dk, kobj
        gc.collect()
        self.assertIsNone(kref())

        # 5. Split dict & STORE_ATTR_WITH_HINT re-tracking.
        class Holder:
            def __init__(self):
                self.x = 1
                self.y = "abc"

        def set_x_hint(obj, val):
            obj.x = val

        h = Holder()
        hd = h.__dict__
        for i in range(200):
            set_x_hint(h, i)
        gc.collect()
        self.assertFalse(gc.is_tracked(hd))
        # Primitive stores through STORE_ATTR_WITH_HINT keep hd untracked.
        for i in range(50):
            set_x_hint(h, i + 1)
        self.assertFalse(gc.is_tracked(hd))
        # Storing a cycle via STORE_ATTR_WITH_HINT must re-track hd immediately.
        href = weakref.ref(h)
        set_x_hint(h, h)
        self.assertTrue(gc.is_tracked(hd))
        del h, hd
        gc.collect()
        self.assertIsNone(href())

        # 6. Hot JIT-M inline dict stores (const str, dyn str u8/u16/u32, int51 u8/u16).
        def jit_store_const_str(d, v):
            d["k0"] = v

        def jit_store_dyn(d, k, v):
            d[k] = v

        # Warm up JIT-M tier 2 on both functions.
        warm_s = {"k0": 0}
        warm_i = {0: 0}
        for i in range(500):
            jit_store_const_str(warm_s, i)
            jit_store_dyn(warm_s, "k0", i)
            jit_store_dyn(warm_i, 0, i)

        for desc, make_dict, key, use_const in [
            ("const_str_u8", lambda: {"k0": 1, "k1": 2}, "k0", True),
            ("dyn_str_u8", lambda: {"k0": 1, "k1": 2}, "k0", False),
            ("dyn_str_u16", lambda: {f"k{i}": i for i in range(300)}, "k0", False),
            ("dyn_str_u32", lambda: {f"k{i}": i for i in range(45000)}, "k0", False),
            ("dyn_int_u8", lambda: {0: 1, 1: 2}, 0, False),
            ("dyn_int_u16", lambda: {i: i for i in range(300)}, 0, False),
        ]:
            with self.subTest(kind=desc):
                d = make_dict()
                m = Box()
                mref = weakref.ref(m)
                gc.collect()
                self.assertFalse(gc.is_tracked(d))
                # Primitive int and str stores must keep d untracked.
                for i in range(50):
                    if use_const:
                        jit_store_const_str(d, i)
                        jit_store_const_str(d, "val")
                    else:
                        jit_store_dyn(d, key, i)
                        jit_store_dyn(d, key, "val")
                self.assertFalse(gc.is_tracked(d))
                # Storing a GC cycle must re-track immediately and reclaim cleanly.
                cyc = [d, m]
                if use_const:
                    jit_store_const_str(d, cyc)
                else:
                    jit_store_dyn(d, key, cyc)
                self.assertTrue(gc.is_tracked(d))
                del d, m, cyc
                gc.collect()
                self.assertIsNone(mref())

        # 7. Hot JIT-T trace loop storing primitives then a cycle on the last iter.
        def trace_loop_store(d, k, vals):
            for v in vals:
                d[k] = v

        d_tr = {"a": 0, "b": 1}
        m = Box()
        mref = weakref.ref(m)
        gc.collect()
        self.assertFalse(gc.is_tracked(d_tr))
        prim_vals = [i for i in range(1500)]
        trace_loop_store(d_tr, "a", prim_vals)
        self.assertFalse(gc.is_tracked(d_tr))
        vals_with_cycle = [i for i in range(1500)]
        vals_with_cycle[-1] = [d_tr, m]
        trace_loop_store(d_tr, "a", vals_with_cycle)
        self.assertTrue(gc.is_tracked(d_tr))
        del d_tr, m, vals_with_cycle
        gc.collect()
        self.assertIsNone(mref())

    @requires_gil_enabled('tests _Py_NO_GC_HEAD list untracking')
    @unittest.skipIf(support.Py_GC, "Py_GC has one generation")
    def test_list_untrack_and_retrack_soundness(self):
        import heapq
        import pickle
        import weakref

        class Box:
            pass

        class ListSub(list):
            pass

        # 1. Empty and primitive-only exact lists start/become untracked;
        # list subclasses stay tracked.
        l_empty = []
        l_ctor = list()
        l_range = list(range(20))
        l_prim = [1, 2, "hi", None, 3.14, True, (1, 2)]
        l_sub = ListSub([1, 2])
        self.assertFalse(gc.is_tracked(l_empty))
        self.assertFalse(gc.is_tracked(l_ctor))
        self.assertFalse(gc.is_tracked(l_range))
        self.assertTrue(gc.is_tracked(l_sub))
        gc.collect()
        gc.collect()
        self.assertFalse(gc.is_tracked(l_empty))
        self.assertFalse(gc.is_tracked(l_ctor))
        self.assertFalse(gc.is_tracked(l_range))
        self.assertFalse(gc.is_tracked(l_prim))
        self.assertTrue(gc.is_tracked(l_sub))

        # gc.get_referents, copy, slice, concat, repeat, pickle preserve
        # semantics and untracked status for primitive lists.
        self.assertIn("hi", gc.get_referents(l_prim))
        self.assertFalse(gc.is_tracked(l_prim.copy()))
        self.assertFalse(gc.is_tracked(l_prim[:3]))
        self.assertFalse(gc.is_tracked(l_prim[::2]))
        self.assertFalse(gc.is_tracked(l_prim + [99]))
        self.assertFalse(gc.is_tracked(l_prim * 2))
        self.assertEqual(pickle.loads(pickle.dumps(l_prim)), l_prim)

        # 2. Nested mutable containers: inner untracks, outer MUST stay tracked
        # so later closing inner.append(outer) is collected with 0 leaks.
        inner = [1, 2]
        outer = [inner]
        gc.collect()
        self.assertFalse(gc.is_tracked(inner))
        self.assertTrue(gc.is_tracked(outer))
        marker = Box()
        mref = weakref.ref(marker)
        outer.append(marker)
        inner.append(outer)
        self.assertTrue(gc.is_tracked(inner))
        del inner, outer, marker
        gc.collect()
        self.assertIsNone(mref())

        # Nested empty list and untracked dict inside list: outer MUST stay tracked.
        inner_empty = []
        outer_e = [inner_empty]
        inner_dict = {"k": 1}
        outer_d = [inner_dict]
        gc.collect()
        self.assertFalse(gc.is_tracked(inner_empty))
        self.assertFalse(gc.is_tracked(inner_dict))
        self.assertTrue(gc.is_tracked(outer_e))
        self.assertTrue(gc.is_tracked(outer_d))
        m1, m2 = Box(), Box()
        r1, r2 = weakref.ref(m1), weakref.ref(m2)
        outer_e.append(m1)
        inner_empty.append(outer_e)
        outer_d.append(m2)
        inner_dict["back"] = outer_d
        self.assertTrue(gc.is_tracked(inner_empty))
        self.assertTrue(gc.is_tracked(inner_dict))
        del inner_empty, outer_e, inner_dict, outer_d, m1, m2
        gc.collect()
        self.assertIsNone(r1())
        self.assertIsNone(r2())

        # 3. Cross-generational safety: Gen-0 list referencing a Gen-2 GC object
        # MUST NOT be untracked during a Gen-0 collection.
        gen2_box = Box()
        gen2_list = [gen2_box]
        gc.collect()
        l_cross = [gen2_list]
        gc.collect(0)
        self.assertTrue(gc.is_tracked(l_cross))
        marker = Box()
        mref = weakref.ref(marker)
        gen2_list.append(l_cross)
        l_cross.append(marker)
        del gen2_box, gen2_list, l_cross, marker
        gc.collect()
        self.assertIsNone(mref())

        # 4. All C mutation paths re-track untracked lists and reclaim cycles.
        def check_cycle_reclaimed(make_list, mutate):
            lst = make_list()
            m = Box()
            mref = weakref.ref(m)
            gc.collect()
            self.assertFalse(gc.is_tracked(lst))
            mutate(lst, m)
            self.assertTrue(gc.is_tracked(lst))
            del lst, m
            gc.collect()
            self.assertIsNone(mref())

        def append_bound(lst, m):
            ap = lst.append
            ap(lst)
            ap(m)

        def assign_ext_slice(lst, m):
            lst[::2] = [lst, m]

        def heap_replace(lst, m):
            heapq.heapreplace(lst, [lst, m])

        def heap_push(lst, m):
            heapq.heappush(lst, [lst, m])

        for desc, make_list, mutate in [
            ("append_empty", lambda: [], lambda l, m: (l.append(l), l.append(m))),
            ("append_grow", lambda: [1, 2, 3, 4], lambda l, m: (l.append(l), l.append(m))),
            ("append_bound", lambda: [1, "a"], append_bound),
            ("setitem", lambda: [1, 2, 3], lambda l, m: (l.__setitem__(0, l), l.__setitem__(1, m))),
            ("insert", lambda: [1, 2], lambda l, m: (l.insert(0, l), l.insert(1, m))),
            ("extend_list", lambda: [1, 2], lambda l, m: l.extend([l, m])),
            ("extend_tuple", lambda: [1, 2], lambda l, m: l.extend((l, m))),
            ("extend_gen", lambda: [1, 2], lambda l, m: l.extend(x for x in (l, m))),
            ("slice_assign", lambda: [1, 2], lambda l, m: l.__setitem__(slice(None), [l, m])),
            ("ext_slice_assign", lambda: [1, 2, 3, 4], assign_ext_slice),
            ("iadd", lambda: [1, 2], lambda l, m: l.__iadd__([l, m])),
            ("heapreplace", lambda: [1], heap_replace),
            ("heappush", lambda: [], heap_push),
        ]:
            with self.subTest(kind=desc):
                check_cycle_reclaimed(make_list, mutate)

        # 5. Hot JIT-M loops: append, bound append, SetItem.ListIndex, and
        # list comprehensions.
        def jit_append(lst, vals):
            for v in vals:
                lst.append(v)

        def jit_bound_append(lst, vals):
            ap = lst.append
            for v in vals:
                ap(v)

        def jit_setitem(lst, vals):
            for i in range(len(vals)):
                lst[i] = vals[i]

        def jit_listcomp_str(s):
            return [s[i] for i in range(len(s))]

        def jit_listcomp_empty(n):
            return [[] for _ in range(n)]

        # Warm up JIT-M / JIT-T on primitive data.
        s200 = "a" * 200
        for _ in range(80):
            tmp = []
            jit_append(tmp, [1, 2, 3, "x", None, 1.5])
            tmp2 = []
            jit_bound_append(tmp2, [1, 2, 3, "x", None, 1.5])
            tmp3 = [0] * 6
            jit_setitem(tmp3, [1, 2, 3, "x", None, 1.5])
            lc1 = jit_listcomp_str(s200)
            lc2 = jit_listcomp_empty(100)
            self.assertFalse(gc.is_tracked(tmp))
            self.assertFalse(gc.is_tracked(tmp2))
            self.assertFalse(gc.is_tracked(tmp3))
            self.assertFalse(gc.is_tracked(lc1))
            self.assertTrue(gc.is_tracked(lc2))
            self.assertFalse(gc.is_tracked(lc2[0]))

        # Hot trace loops (1500+ iters) storing primitives then a cycle on last iter.
        prim_vals = [i if (i & 1) else f"s{i}" for i in range(1500)]
        for desc, runner, make_target in [
            ("trace_append", jit_append, lambda: []),
            ("trace_bound_append", jit_bound_append, lambda: []),
            ("trace_setitem", jit_setitem, lambda: [0] * 1500),
        ]:
            with self.subTest(loop=desc):
                target = make_target()
                m = Box()
                mref = weakref.ref(m)
                gc.collect()
                self.assertFalse(gc.is_tracked(target))
                runner(target, prim_vals)
                self.assertFalse(gc.is_tracked(target))

                target2 = make_target()
                gc.collect()
                self.assertFalse(gc.is_tracked(target2))
                vals_cyc = list(prim_vals)
                vals_cyc[-1] = [target2, m]
                runner(target2, vals_cyc)
                self.assertTrue(gc.is_tracked(target2))
                del target, target2, m, vals_cyc
                gc.collect()
                self.assertIsNone(mref())

        # List comprehensions with nested empty lists that later form cycles
        # must reclaim with 0 leaks.
        m = Box()
        mref = weakref.ref(m)
        nested = jit_listcomp_empty(100)
        self.assertTrue(gc.is_tracked(nested))
        self.assertFalse(gc.is_tracked(nested[0]))
        nested[0].append(nested)
        nested[0].append(m)
        self.assertTrue(gc.is_tracked(nested[0]))
        del nested, m
        gc.collect()
        self.assertIsNone(mref())

        # 6. Verify 0 leaks and 0 growth/retrack side-exits in JIT-T for both
        # primitive list comprehensions [s[i] for i in range(200)] and
        # GC-containing list comprehensions [[] for _ in range(100)].
        if _testinternalcapi is not None and hasattr(_testinternalcapi, "trace_summary"):
            script = textwrap.dedent("""
                import gc, weakref, _testinternalcapi as capi

                class Box:
                    pass

                s = "abcdefghij" * 20

                def comp_str():
                    return [s[i] for i in range(200)]

                def comp_empty():
                    return [[] for _ in range(100)]

                res_str = list(map(lambda _: comp_str(), range(120)))
                res_emp = list(map(lambda _: comp_empty(), range(120)))
                assert all(len(x) == 200 and not gc.is_tracked(x) for x in res_str)
                assert all(len(x) == 100 and gc.is_tracked(x) and not gc.is_tracked(x[0])
                           for x in res_emp)

                # Close cycle through an empty inner list from JIT-T comp_empty
                m = Box()
                mref = weakref.ref(m)
                cyc_outer = comp_empty()
                cyc_outer[0].append(cyc_outer)
                cyc_outer[0].append(m)
                assert gc.is_tracked(cyc_outer[0])
                del cyc_outer, m
                gc.collect()
                assert mref() is None

                summary = capi.trace_summary()
                assert summary["sides_compiled"] == 0, summary
                assert summary["aborts"].get("thrash", 0) == 0, summary
                assert summary["trees_unlinked"] == 0, summary
            """)
            assert_python_ok("-c", script, PYJIT_TRACE="on")

    @requires_gil_enabled('tests _Py_NO_GC_HEAD fused gather/deduce and gen1 card scan')
    @unittest.skipIf(support.Py_GC, "Py_GC has one generation")
    def test_gen1_card_fastpath_and_fused_deduce_soundness(self):
        import weakref

        class Node:
            def __init__(self, tag):
                self.tag = tag
                self.child = None

        class Resurrector:
            saved = []
            def __init__(self, tag):
                self.tag = tag
                self.peer = None
            def __del__(self):
                Resurrector.saved.append(self)

        # Populate Gen-2 with long-lived instances & dicts, leaving zero Gen-1 objects.
        gen2 = [Node(f"old-{i}") for i in range(500)]
        gc.collect()
        gc.collect()
        self.assertEqual(len(gc.get_objects(0)), 0)
        self.assertEqual(len(gc.get_objects(1)), 0)

        # Allocate fresh Gen-0 cycles + live objects on pages that have py_has_gen1 == 0,
        # then directly run Gen-1 collection (exercises Gen-1 dirty-card fast path).
        a = Node("cyc-a")
        b = Node("cyc-b")
        a.child = b
        b.child = a
        wr_a = weakref.ref(a)
        live_leaf = Node("live-leaf")
        live_root = Node("live-root")
        live_root.child = live_leaf
        del a, b

        collected = gc.collect(1)
        self.assertGreaterEqual(collected, 2)
        self.assertIsNone(wr_a())
        self.assertEqual(live_root.child.tag, "live-leaf")
        self.assertIn(live_root, gc.get_objects(2))
        self.assertIn(live_leaf, gc.get_objects(2))

        # Test resurrection + weakref callback + freeze/unfreeze with fused deduce.
        Resurrector.saved.clear()
        r1 = Resurrector("r1")
        r2 = Resurrector("r2")
        r1.peer = r2
        r2.peer = r1
        wr_called = []
        wr_r1 = weakref.ref(r1, lambda ref: wr_called.append(True))
        del r1, r2
        gc.collect(0)
        self.assertEqual(len(wr_called), 1)
        self.assertEqual(len(Resurrector.saved), 2)
        Resurrector.saved.clear()
        gc.collect()
        self.assertIsNone(wr_r1())

        # Freeze / unfreeze round-trip.
        frozen_node = Node("frozen")
        gc.freeze()
        try:
            self.assertGreater(gc.get_freeze_count(), 0)
            self.assertNotIn(frozen_node, gc.get_objects())
        finally:
            gc.unfreeze()
        self.assertEqual(gc.get_freeze_count(), 0)
        self.assertIn(frozen_node, gc.get_objects(2))
        del gen2, live_root, live_leaf, frozen_node

    @requires_gil_enabled('tests _Py_NO_GC_HEAD untracked gen0 accounting')
    @unittest.skipIf(support.Py_GC, "Py_GC has one generation")
    def test_untracked_containers_no_phantom_gen0_count(self):
        import weakref

        class Box:
            pass

        # 1. Primitive-only tuples from list/dict/nested-tuple start untracked
        # immediately (without waiting for a GC collection).
        prim_list = [1, 2, "abc", None, 3.5]
        self.assertFalse(gc.is_tracked(prim_list))
        t_from_list = tuple(prim_list)
        self.assertFalse(gc.is_tracked(t_from_list))

        nested_prim_tuple = ((1, 2), ("a", "b"))
        self.assertFalse(gc.is_tracked(nested_prim_tuple))

        d_prim = {"a": 1, "b": "two", "c": (3, 4)}
        self.assertFalse(gc.is_tracked(d_prim))
        self.assertFalse(gc.is_tracked({}))
        self.assertFalse(gc.is_tracked(dict()))
        self.assertFalse(gc.is_tracked(d_prim | {"d": 5}))
        self.assertFalse(gc.is_tracked(dict.fromkeys(["x", "y"], 0)))

        for pair in d_prim.items():
            self.assertFalse(gc.is_tracked(pair))
        d_pop = {"k": 1, "k2": "v"}
        self.assertFalse(gc.is_tracked(d_pop.popitem()))

        # GC-containing tuples from list/dict MUST still be tracked.
        b = Box()
        self.assertTrue(gc.is_tracked(tuple([b, 1])))
        self.assertTrue(gc.is_tracked(next(iter({"k": b}.items()))))
        self.assertTrue(gc.is_tracked({"k": b}.popitem()))
        self.assertTrue(gc.is_tracked(((1, 2), [])))

        # 2. Allocating 100,000 untracked containers must NOT bump gen-0 count
        # or fire phantom gen-0 collections (with automatic GC enabled).
        was_enabled = gc.isenabled()
        gc.enable()
        try:
            def churn_untracked():
                for i in range(25_000):
                    _ = []
                    _ = {}
                    _ = [1, 2, 3]
                    _ = tuple([i, i + 1])

            # Warm up JIT-M on churn_untracked first.
            churn_untracked()
            gc.collect()
            colls_before = gc.get_stats()[0]["collections"]
            cnt_before = gc.get_count()[0]
            churn_untracked()
            cnt_after = gc.get_count()[0]
            colls_after = gc.get_stats()[0]["collections"]
            self.assertEqual(colls_after, colls_before)
            self.assertLess(cnt_after - cnt_before, 50)

            # Also test live (non-freelist-recycled) untracked containers overflowing
            # freelists: neither allocation nor deletion should trigger phantom GC
            # or underflow gen-0 count.
            gc.collect()
            colls_before = gc.get_stats()[0]["collections"]
            cnt_before = gc.get_count()[0]
            live_tuples = [tuple([i, i + 1]) for i in range(5000)]
            self.assertFalse(gc.is_tracked(live_tuples[0]))
            self.assertFalse(gc.is_tracked(live_tuples[-1]))
            colls_after = gc.get_stats()[0]["collections"]
            cnt_after = gc.get_count()[0]
            self.assertEqual(colls_after, colls_before)
            self.assertLess(cnt_after - cnt_before, 50)
            del live_tuples

            # 3. Untracked -> tracked transitions on cyclic leaks MUST still count
            # and trigger automatic Gen-0 collection cleanly (both list and dict).
            def leak_list_cycles():
                wrs = []
                for _ in range(3000):
                    a = []
                    b_obj = Box()
                    a.append(a)
                    a.append(b_obj)
                    wrs.append(weakref.ref(b_obj))
                return wrs

            def leak_dict_cycles():
                wrs = []
                for _ in range(3000):
                    d = {}
                    b_obj = Box()
                    d["self"] = d
                    d["b"] = b_obj
                    wrs.append(weakref.ref(b_obj))
                return wrs

            gc.collect()
            c0 = gc.get_stats()[0]["collections"]
            wrs_l = leak_list_cycles()
            self.assertGreater(gc.get_stats()[0]["collections"], c0)
            gc.collect()
            self.assertTrue(all(r() is None for r in wrs_l))

            c0 = gc.get_stats()[0]["collections"]
            wrs_d = leak_dict_cycles()
            self.assertGreater(gc.get_stats()[0]["collections"], c0)
            gc.collect()
            self.assertTrue(all(r() is None for r in wrs_d))
        finally:
            if not was_enabled:
                gc.disable()

        # 4. O(1) untracked-source list slice/extend skip vs tracked-source retrack.
        src_u = [1, 2, 3, 4, 5]
        dst = [10, 20]
        self.assertFalse(gc.is_tracked(src_u))
        self.assertFalse(gc.is_tracked(dst))
        dst.extend(src_u)
        self.assertFalse(gc.is_tracked(dst))
        dst[1:3] = src_u
        self.assertFalse(gc.is_tracked(dst))
        dst[::2] = [9] * len(dst[::2])
        self.assertFalse(gc.is_tracked(dst))

        src_t = [1, Box()]
        self.assertTrue(gc.is_tracked(src_t))
        dst2 = [10, 20]
        dst2.extend(src_t)
        self.assertTrue(gc.is_tracked(dst2))
        dst3 = [10, 20, 30]
        dst3[0:2] = src_t
        self.assertTrue(gc.is_tracked(dst3))
        dst4 = [10, 20, 30, 40]
        dst4[::2] = src_t
        self.assertTrue(gc.is_tracked(dst4))

    @requires_gil_enabled('tests _Py_NO_GC_HEAD uncounted container freelists')
    @unittest.skipIf(support.Py_GC, "Py_GC has one generation")
    def test_uncounted_container_freelists_exact_gen0_accounting(self):
        import types
        import weakref

        class Box:
            pass

        was_enabled = gc.isenabled()
        gc.disable()
        try:
            # 1. Allocate -> free to freelist -> pop -> mutate untracked->tracked
            # -> free -> sys._clear_internal_caches() must keep exact gen0 count
            # with zero drift and zero underflow for lists (embedded & large),
            # dicts, and tuples (1..4-tuples).
            def exercise_freelist_roundtrip(n):
                box = Box()
                # Fill freelists with untracked containers.
                u_lists = [[] for _ in range(n)]
                u_big_lists = [list(range(10)) for _ in range(n)]
                u_dicts = [{} for _ in range(n)]
                u_t2 = [tuple([i, i + 1]) for i in range(n)]
                u_t3 = [tuple([i, "k", None]) for i in range(n)]
                del u_lists, u_big_lists, u_dicts, u_t2, u_t3

                # Pop from freelists as untracked, then mutate half to tracked.
                p_lists = [[] for _ in range(n)]
                p_big_lists = [list(range(10)) for _ in range(n)]
                p_dicts = [{} for _ in range(n)]
                for i in range(n):
                    assert not gc.is_tracked(p_lists[i])
                    assert not gc.is_tracked(p_big_lists[i])
                    assert not gc.is_tracked(p_dicts[i])
                    if i & 1:
                        p_lists[i].append(box)
                        p_big_lists[i].append(box)
                        p_dicts[i]["b"] = box
                        assert gc.is_tracked(p_lists[i])
                        assert gc.is_tracked(p_big_lists[i])
                        assert gc.is_tracked(p_dicts[i])
                # Free mixed tracked + untracked containers back to freelists.
                del p_lists, p_big_lists, p_dicts

                # Pop from freelists as immediately tracked containers.
                t_lists = [[box] for _ in range(n)]
                t_t2 = [(box, i) for i in range(n)]
                t_t1 = [(box,) for _ in range(n)]
                for i in range(n):
                    assert gc.is_tracked(t_lists[i])
                    assert gc.is_tracked(t_t2[i])
                    assert gc.is_tracked(t_t1[i])
                del t_lists, t_t2, t_t1, box

            # Warm up JIT-M on exercise_freelist_roundtrip first.
            for _ in range(60):
                exercise_freelist_roundtrip(40)

            gc.collect()
            sys._clear_internal_caches()
            base_cnt = gc.get_count()[0]

            # Repeat roundtrips + freelist clears: net gen0 count must stay exact!
            for _ in range(20):
                exercise_freelist_roundtrip(60)
                sys._clear_internal_caches()
            after_cnt = gc.get_count()[0]
            self.assertLessEqual(abs(after_cnt - base_cnt), 8,
                                 f"gen0 count drifted: {base_cnt} -> {after_cnt}")

            # 2. Verify untracked freelist-reused container becoming tracked bumps
            # gen0 count by +1 and freeing decrements by -1 (no lost UNCOUNTED bit).
            # Push an untracked dict & list onto freelists.
            tmp_d = {}
            tmp_l = []
            del tmp_d, tmp_l
            # Raise base_cnt above 0 so any erroneous extra decrement is visible.
            anchor = [Box() for _ in range(100)]
            item = anchor[0]
            c0 = gc.get_count()[0]
            d = {}
            l = []
            d_tracked_0 = gc.is_tracked(d)
            l_tracked_0 = gc.is_tracked(l)
            c1 = gc.get_count()[0]
            d["x"] = item
            l.append(item)
            d_tracked_1 = gc.is_tracked(d)
            l_tracked_1 = gc.is_tracked(l)
            c2 = gc.get_count()[0]
            del d, l
            c3 = gc.get_count()[0]
            # Evict the freelist entries: must NOT decrement gen0 count again!
            sys._clear_internal_caches()
            c4 = gc.get_count()[0]
            self.assertFalse(d_tracked_0)
            self.assertFalse(l_tracked_0)
            self.assertEqual(c1, c0)
            self.assertTrue(d_tracked_1)
            self.assertTrue(l_tracked_1)
            self.assertEqual(c2, c0 + 2)
            self.assertEqual(c3, c0)
            self.assertEqual(c4, c0)
            del anchor, item

            # 3. Verify JIT-M tracked 1/2-tuple allocation & drop does not drift gen0.
            def churn_tracked_tuples(obj, n):
                for i in range(n):
                    t1 = (obj,)
                    t2 = (obj, obj)
                    _ = t1[0], t2[1]

            box = Box()
            for _ in range(200):
                churn_tracked_tuples(box, 10)
            gc.collect()
            c_before = gc.get_count()[0]
            churn_tracked_tuples(box, 1500)
            c_after = gc.get_count()[0]
            self.assertLessEqual(abs(c_after - c_before), 4,
                                 f"tracked tuple JIT drift: {c_before} -> {c_after}")
            del box

            # 4. Verify Gen-2 cycle collection across devirtualized types:
            # function/cell closure cycle, bound method cycle, weakref callback
            # cycle, and module cycle.
            wrs = []

            def make_func_cell_cycle():
                b = Box()
                wrs.append(weakref.ref(b))
                def f():
                    return f, b
                return f

            def make_method_cycle():
                b = Box()
                wrs.append(weakref.ref(b))
                b.m = b.__repr__
                return b

            def make_weakref_cb_cycle():
                target = Box()
                holder = Box()
                wrs.append(weakref.ref(holder))
                def cb(ref):
                    return holder
                r = weakref.ref(target, cb)
                holder.r = r
                holder.cb = cb
                return target, holder

            def make_module_cycle():
                m = types.ModuleType("_gc_cycle_test_mod")
                b = Box()
                wrs.append(weakref.ref(b))
                m.self_ref = m
                m.box = b
                return m

            c1 = make_func_cell_cycle()
            c2 = make_method_cycle()
            c3 = make_weakref_cb_cycle()
            c4 = make_module_cycle()
            # Promote all cycles to Gen-2 while alive.
            gc.collect()
            gc.collect()
            del c1, c2, c3, c4
            # Gen-2 collection MUST reclaim all 4 cycles!
            gc.collect()
            self.assertTrue(all(r() is None for r in wrs),
                            f"uncollected Gen-2 cycles: {[r() for r in wrs]}")
        finally:
            if was_enabled:
                gc.enable()


class GCCallbackTests(unittest.TestCase):
    def setUp(self):
        # Save gc state and disable it.
        self.enabled = gc.isenabled()
        gc.disable()
        self.debug = gc.get_debug()
        gc.set_debug(0)
        gc.callbacks.append(self.cb1)
        gc.callbacks.append(self.cb2)
        self.othergarbage = []

    def tearDown(self):
        # Restore gc state
        del self.visit
        gc.callbacks.remove(self.cb1)
        gc.callbacks.remove(self.cb2)
        gc.set_debug(self.debug)
        if self.enabled:
            gc.enable()
        # destroy any uncollectables
        gc.collect()
        for obj in gc.garbage:
            if isinstance(obj, Uncollectable):
                obj.partner = None
        del gc.garbage[:]
        del self.othergarbage
        gc.collect()

    def preclean(self):
        # Remove all fluff from the system.  Invoke this function
        # manually rather than through self.setUp() for maximum
        # safety.
        self.visit = []
        gc.collect()
        garbage, gc.garbage[:] = gc.garbage[:], []
        self.othergarbage.append(garbage)
        self.visit = []

    def cb1(self, phase, info):
        self.visit.append((1, phase, dict(info)))

    def cb2(self, phase, info):
        self.visit.append((2, phase, dict(info)))
        if phase == "stop" and hasattr(self, "cleanup"):
            # Clean Uncollectable from garbage
            uc = [e for e in gc.garbage if isinstance(e, Uncollectable)]
            gc.garbage[:] = [e for e in gc.garbage
                             if not isinstance(e, Uncollectable)]
            for e in uc:
                e.partner = None

    def test_collect(self):
        self.preclean()
        gc.collect()
        # Algorithmically verify the contents of self.visit
        # because it is long and tortuous.

        # Count the number of visits to each callback
        n = [v[0] for v in self.visit]
        n1 = [i for i in n if i == 1]
        n2 = [i for i in n if i == 2]
        self.assertEqual(n1, [1]*2)
        self.assertEqual(n2, [2]*2)

        # Count that we got the right number of start and stop callbacks.
        n = [v[1] for v in self.visit]
        n1 = [i for i in n if i == "start"]
        n2 = [i for i in n if i == "stop"]
        self.assertEqual(n1, ["start"]*2)
        self.assertEqual(n2, ["stop"]*2)

        # Check that we got the right info dict for all callbacks
        for v in self.visit:
            info = v[2]
            self.assertIn("generation", info)
            self.assertIn("collected", info)
            self.assertIn("uncollectable", info)
            self.assertIn("candidates", info)
            self.assertIn("duration", info)

    def test_collect_generation(self):
        self.preclean()
        gc.collect(2)
        for v in self.visit:
            info = v[2]
            self.assertEqual(info["generation"], 2)

    @cpython_only
    @unittest.skipIf(support.Py_GC, "Py_GC collects all garbage, not only cycles")
    def test_collect_garbage(self):
        self.preclean()
        # Each of these cause two objects to be garbage.  A discarded result
        # stays in its frame until the frame ends, so they are made in one:
        def make_garbage():
            Uncollectable()
            Uncollectable()
            C1055820(666)
        make_garbage()
        gc.collect()
        for v in self.visit:
            if v[1] != "stop":
                continue
            info = v[2]
            self.assertEqual(info["collected"], 1)
            self.assertEqual(info["uncollectable"], 4)

        # We should now have the Uncollectables in gc.garbage
        self.assertEqual(len(gc.garbage), 4)
        for e in gc.garbage:
            self.assertIsInstance(e, Uncollectable)

        # Now, let our callback handle the Uncollectable instances
        self.cleanup=True
        self.visit = []
        gc.garbage[:] = []
        gc.collect()
        for v in self.visit:
            if v[1] != "stop":
                continue
            info = v[2]
            self.assertEqual(info["collected"], 0)
            self.assertEqual(info["uncollectable"], 2)

        # Uncollectables should be gone
        self.assertEqual(len(gc.garbage), 0)


    @requires_subprocess()
    @unittest.skipIf(not support.built_with_c_assertions(),
                     'built without C assertions')
    @support.requires_refcounting
    def test_refcount_errors(self):
        self.preclean()
        # Verify the "handling" of objects with broken refcounts

        # Skip the test if ctypes is not available
        import_module("ctypes")

        import subprocess
        code = textwrap.dedent('''
            from test.support import gc_collect, SuppressCrashReport
            import ctypes.util

            @ctypes.util.wrap_dll_function(ctypes.pythonapi)
            def Py_DecRef(o: ctypes.py_object) -> None:
                pass

            a = [1, 2, 3]
            b = [a, a]
            a.append(b)

            # Avoid coredump when Py_FatalError() calls abort()
            SuppressCrashReport().__enter__()

            # Simulate the refcount of "a" being too low (compared to the
            # references held on it by live data), but keeping it above zero
            # (to avoid deallocating it):
            Py_DecRef(a)
            del a
            del b

            # The garbage collector should now have a fatal error
            # when it reaches the broken object
            gc_collect()
        ''')
        p = subprocess.Popen([sys.executable, "-c", code],
                             stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE)
        stdout, stderr = p.communicate()
        p.stdout.close()
        p.stderr.close()
        # Verify that stderr has a useful error message:
        self.assertRegex(stderr,
            br'gc.*\.c:[0-9]+: .*: Assertion "gc_get_refs\(.+\) .*" failed.')
        self.assertRegex(stderr,
            br'refcount is too small')
        # "address : 0x7fb5062efc18"
        # "address : 7FB5062EFC18"
        address_regex = br'[0-9a-fA-Fx]+'
        self.assertRegex(stderr,
            br'object address  : ' + address_regex)
        self.assertRegex(stderr,
            br'object refcount : 1')
        self.assertRegex(stderr,
            br'object type     : ' + address_regex)
        self.assertRegex(stderr,
            br'object type name: list')
        self.assertRegex(stderr,
            br'object repr     : \[1, 2, 3, \[\[...\], \[...\]\]\]')


class GCTogglingTests(unittest.TestCase):
    def setUp(self):
        gc.enable()

    def tearDown(self):
        gc.disable()

    @unittest.skipIf(Py_GIL_DISABLED, "requires GC generations or increments")
    @unittest.skipIf(support.Py_GC, "Py_GC has one generation")
    def test_bug1055820c(self):
        # Corresponds to temp2c.py in the bug report.  This is pretty
        # elaborate.

        c0 = C1055820(0)
        # Move c0 into generation 2.
        gc.collect()

        c1 = C1055820(1)
        c1.keep_c0_alive = c0
        del c0.loop # now only c1 keeps c0 alive

        c2 = C1055820(2)
        c2wr = weakref.ref(c2) # no callback!

        ouch = []
        def callback(ignored):
            ouch[:] = [c2wr()]

        # The callback gets associated with a wr on an object in generation 2.
        c0wr = weakref.ref(c0, callback)

        c0 = c1 = c2 = None

        # What we've set up:  c0, c1, and c2 are all trash now.  c0 is in
        # generation 2.  The only thing keeping it alive is that c1 points to
        # it. c1 and c2 are in generation 0, and are in self-loops.  There's a
        # global weakref to c2 (c2wr), but that weakref has no callback.
        # There's also a global weakref to c0 (c0wr), and that does have a
        # callback, and that callback references c2 via c2wr().
        #
        #               c0 has a wr with callback, which references c2wr
        #               ^
        #               |
        #               |     Generation 2 above dots
        #. . . . . . . .|. . . . . . . . . . . . . . . . . . . . . . . .
        #               |     Generation 0 below dots
        #               |
        #               |
        #            ^->c1   ^->c2 has a wr but no callback
        #            |  |    |  |
        #            <--v    <--v
        #
        # So this is the nightmare:  when generation 0 gets collected, we see
        # that c2 has a callback-free weakref, and c1 doesn't even have a
        # weakref.  Collecting generation 0 doesn't see c0 at all, and c0 is
        # the only object that has a weakref with a callback.  gc clears c1
        # and c2.  Clearing c1 has the side effect of dropping the refcount on
        # c0 to 0, so c0 goes away (despite that it's in an older generation)
        # and c0's wr callback triggers.  That in turn materializes a reference
        # to c2 via c2wr(), but c2 gets cleared anyway by gc.

        # We want to let gc happen "naturally", to preserve the distinction
        # between generations.
        junk = []
        i = 0
        detector = GC_Detector()
        if Py_GIL_DISABLED or support.Py_GC:
            # The free-threaded and Py_GC builds don't have multiple
            # generations, so just trigger a GC manually.
            gc.collect()
        assert not detector.gc_happened
        class _Tracked:
            pass
        while not detector.gc_happened:
            i += 1
            if i > 10000:
                self.fail("gc didn't happen after 10000 iterations")
            self.assertEqual(len(ouch), 0)
            junk.append(_Tracked())  # this will eventually trigger gc

        self.assertEqual(len(ouch), 1)  # else the callback wasn't invoked
        for x in ouch:
            # If the callback resurrected c2, the instance would be damaged,
            # with an empty __dict__.
            self.assertEqual(x, None)

    @gc_threshold(1000, 0, 0)
    @unittest.skipIf(Py_GIL_DISABLED, "requires GC generations or increments")
    def test_bug1055820d(self):
        # Corresponds to temp2d.py in the bug report.  This is very much like
        # test_bug1055820c, but uses a __del__ method instead of a weakref
        # callback to sneak in a resurrection of cyclic trash.

        ouch = []
        class D(C1055820):
            def __del__(self):
                ouch[:] = [c2wr()]

        d0 = D(0)
        # Move all the above into generation 2.
        gc.collect()

        c1 = C1055820(1)
        c1.keep_d0_alive = d0
        del d0.loop # now only c1 keeps d0 alive

        c2 = C1055820(2)
        c2wr = weakref.ref(c2) # no callback!

        d0 = c1 = c2 = None

        # What we've set up:  d0, c1, and c2 are all trash now.  d0 is in
        # generation 2.  The only thing keeping it alive is that c1 points to
        # it.  c1 and c2 are in generation 0, and are in self-loops.  There's
        # a global weakref to c2 (c2wr), but that weakref has no callback.
        # There are no other weakrefs.
        #
        #               d0 has a __del__ method that references c2wr
        #               ^
        #               |
        #               |     Generation 2 above dots
        #. . . . . . . .|. . . . . . . . . . . . . . . . . . . . . . . .
        #               |     Generation 0 below dots
        #               |
        #               |
        #            ^->c1   ^->c2 has a wr but no callback
        #            |  |    |  |
        #            <--v    <--v
        #
        # So this is the nightmare:  when generation 0 gets collected, we see
        # that c2 has a callback-free weakref, and c1 doesn't even have a
        # weakref.  Collecting generation 0 doesn't see d0 at all.  gc clears
        # c1 and c2.  Clearing c1 has the side effect of dropping the refcount
        # on d0 to 0, so d0 goes away (despite that it's in an older
        # generation) and d0's __del__ triggers.  That in turn materializes
        # a reference to c2 via c2wr(), but c2 gets cleared anyway by gc.

        # We want to let gc happen "naturally", to preserve the distinction
        # between generations.
        detector = GC_Detector()
        junk = []
        i = 0
        if Py_GIL_DISABLED or support.Py_GC:
            # The free-threaded and Py_GC builds don't have multiple
            # generations, so just trigger a GC manually.
            gc.collect()
        class _Tracked:
            pass
        while not detector.gc_happened:
            i += 1
            if i > 10000:
                self.fail("gc didn't happen after 10000 iterations")
            self.assertEqual(len(ouch), 0)
            junk.append(_Tracked())  # this will eventually trigger gc

        self.assertEqual(len(ouch), 1)  # else __del__ wasn't invoked
        for x in ouch:
            # If __del__ resurrected c2, the instance would be damaged, with an
            # empty __dict__.
            self.assertEqual(x, None)

    @gc_threshold(1000, 0, 0)
    @unittest.skipIf(support.Py_GC, "Py_GC's trigger is at least the live "
                     "heap")
    def test_indirect_calls_with_gc_disabled(self):
        class _Tracked:
            pass
        junk = []
        i = 0
        detector = GC_Detector()
        while not detector.gc_happened:
            i += 1
            if i > 10000:
                self.fail("gc didn't happen after 10000 iterations")
            junk.append(_Tracked())  # this will eventually trigger gc

        try:
            gc.disable()
            junk = []
            i = 0
            detector = GC_Detector()
            while not detector.gc_happened:
                i += 1
                if i > 10000:
                    break
                junk.append(_Tracked())  # this may eventually trigger gc (if it is enabled)

            self.assertEqual(i, 10001)
        finally:
            gc.enable()

    def test_get_count_nonnegative(self):
        xs = [[] for _ in range(1500)]
        gc.collect()
        del xs[:1000]
        self.assertGreaterEqual(gc.get_count()[0], 0)

    @gc_threshold(1000, 0, 0)
    @unittest.skipIf(support.Py_GC, "Py_GC's trigger is at least the live "
                     "heap")
    def test_get_count_does_not_prevent_collection(self):
        class _Tracked:
            pass
        junk = []
        gc.collect()
        detector = GC_Detector()
        for _ in range(10000):
            junk.append(_Tracked())
            gc.get_count()
            if detector.gc_happened:
                break
        else:
            self.fail("gc didn't happen after 10000 iterations")

    # Ensure that setting *threshold0* to zero disables collection.
    @gc_threshold(0)
    def test_threshold_zero(self):
        junk = []
        i = 0
        detector = GC_Detector()
        while not detector.gc_happened:
            i += 1
            if i > 50000:
                break
            junk.append(set())  # this may eventually trigger gc (if it is enabled)

        self.assertEqual(i, 50001)




class GCDevirtAndHeapScanTests(unittest.TestCase):
    def test_subtype_traverse_deep_hierarchy_and_slots(self):
        # Multi-level inheritance with __slots__ across levels, inline values,
        # materialized __dict__, and weakrefs.
        class BaseSlots:
            __slots__ = ("a", "b", "__weakref__")

        class MidSlots(BaseSlots):
            __slots__ = ("c", "d")

        class LeafSlots(MidSlots):
            __slots__ = ("e",)

        class LeafWithDict(MidSlots):
            pass

        class TupleWithSlots(tuple):
            __slots__ = ("extra", "__weakref__")

        class DictWithSlots(dict):
            __slots__ = ("extra", "__weakref__")

        class ListWithSlots(list):
            __slots__ = ("extra", "__weakref__")

        gc.collect()
        wrs = []

        # 1. Pure multi-level __slots__ cycle (partially unset slots too)
        s1 = LeafSlots()
        s2 = LeafSlots()
        s1.a = s2
        s2.e = s1
        s1.c = 42  # inline int alongside heap object slots
        wrs.append(weakref.ref(s1))
        wrs.append(weakref.ref(s2))
        del s1, s2

        # 2. Mixed __slots__ + inline values AND materialized __dict__
        d1 = LeafWithDict()
        d2 = LeafWithDict()
        d1.a = d2
        d2.x = d1
        d2.y = "payload"
        self.assertIsInstance(d2.__dict__, dict)  # materialize managed dict
        wrs.append(weakref.ref(d1))
        wrs.append(weakref.ref(d2))
        del d1, d2

        # 3. Variable-size tuple subclass with _Py_AFTER_ITEMS __slots__
        t1 = TupleWithSlots((1, 2, 3))
        t2 = TupleWithSlots((4, t1))
        t1.extra = t2
        wrs.append(weakref.ref(t1))
        wrs.append(weakref.ref(t2))
        del t1, t2

        # 4. Builtin dict/list subclasses with __slots__ + C basetraverse
        md = DictWithSlots(k="v")
        ml = ListWithSlots([1, 2])
        md.extra = ml
        ml.extra = md
        md["self_list"] = ml
        ml.append(md)
        wrs.append(weakref.ref(md))
        wrs.append(weakref.ref(ml))
        del md, ml

        # 5. Heap type self-reference cycle through instance
        class Ephemeral:
            __slots__ = ("x", "__weakref__")
        inst = Ephemeral()
        Ephemeral.holder = inst
        wrs.append(weakref.ref(Ephemeral))
        wrs.append(weakref.ref(inst))
        del Ephemeral, inst

        gc.collect()
        for wr in wrs:
            self.assertIsNone(wr())

    def test_fragmented_heap_churn_and_generations(self):
        # Exercise free-list-free mimalloc page scanning across HEAP_GC,
        # HEAP_GC_PRE8, and HEAP_GC_PRE with heavy fragmentation and page reuse.
        class InlineObj:
            def __init__(self, v):
                self.v = v

        class SlotWRObj:
            __slots__ = ("v", "w", "__weakref__")
            def __init__(self, v):
                self.v = v

        gc.collect()
        survivors = []
        dead_wrs = []

        for round_idx in range(6):
            batch = []
            for i in range(600):
                d = {"key": f"k{i}", "seq": i, "payload": "x" * 64}
                lst = [d, i]
                inl = InlineObj(lst)
                sl = SlotWRObj(inl)
                if i % 3 == 0:
                    # Drop alternating blocks to fragment mimalloc pages
                    continue
                if i % 7 == 0:
                    # Create collectible cycle across all 3 GC heap kinds
                    sl.w = sl
                    d["cycle"] = sl
                    dead_wrs.append(weakref.ref(sl))
                    continue
                batch.append((d, lst, inl, sl))
            # Keep a sparse subset alive across generations
            survivors.extend(batch[::15])
            del batch
            gc.collect(round_idx % 3)

        gc.collect()
        for wr in dead_wrs:
            self.assertIsNone(wr())

        # Verify gc.get_objects() and surviving objects remain intact
        objs = gc.get_objects()
        self.assertGreater(len(objs), len(survivors))
        for d, lst, inl, sl in survivors:
            self.assertIs(sl.v, inl)
            self.assertIs(inl.v, lst)
            self.assertIs(lst[0], d)

    def test_prefetch_ring_and_edge_skip_boundary_cycles(self):
        # Exercise 16-slot prefetch ring wraparound, duplicate edges,
        # primitive-only dicts mixed with cyclic graphs, and resurrection.
        class Node:
            __slots__ = ("next", "meta", "__weakref__")
            def __init__(self, meta):
                self.next = None
                self.meta = meta

        gc.collect()
        wrs = []
        # Primitive-only dicts (zero collecting edges in Step 2 -> skipped in Step 4)
        prim_dicts = [{"k": f"v{i}", "n": i, "f": float(i)} for i in range(400)]

        # Cycles of lengths around prefetch ring boundary (1, 2, 15, 16, 17, 33)
        for clen in (1, 2, 15, 16, 17, 33):
            nodes = [Node({"id": j, "tag": "p"}) for j in range(clen)]
            for j in range(clen):
                nodes[j].next = nodes[(j + 1) % clen]
            # Duplicate edges to stress multi-decrement in ring
            dup = [nodes[0], nodes[0], nodes[0]]
            nodes[0].meta = dup
            for nd in nodes:
                wrs.append(weakref.ref(nd))
            del nodes, dup, nd

        gc.collect()
        for wr in wrs:
            self.assertIsNone(wr())
        self.assertEqual(len(prim_dicts), 400)
        self.assertEqual(prim_dicts[399]["n"], 399)

    def test_cross_thread_free_with_gc(self):
        # Exercise mi_free_block_mt clearing pre-header GC objects freed by
        # another thread before a GC heap scan.
        import threading

        class SlotWR:
            __slots__ = ("x", "__weakref__")
            def __init__(self, x):
                self.x = x

        class InlineInst:
            def __init__(self, x):
                self.x = x

        box = []
        ready = threading.Event()
        done = threading.Event()

        def worker():
            objs = [(SlotWR(i), InlineInst(i), {"k": i}) for i in range(400)]
            box.extend(objs)
            ready.set()
            done.wait()

        t = threading.Thread(target=worker)
        t.start()
        ready.wait()
        # Free objects allocated by worker on the main thread (cross-thread free)
        del box[::2]
        gc.collect(0)
        gc.collect(2)
        del box[:]
        done.set()
        t.join()
        gc.collect()


class PythonFinalizationTests(unittest.TestCase):
    def test_ast_fini(self):
        # bpo-44184: Regression test for subtype_dealloc() when deallocating
        # an AST instance also destroy its AST type: subtype_dealloc() must
        # not access the type memory after deallocating the instance, since
        # the type memory can be freed as well. The test is also related to
        # _PyAST_Fini() which clears references to AST types.
        code = textwrap.dedent("""
            import ast
            import codecs
            from test import support

            # Small AST tree to keep their AST types alive
            tree = ast.parse("def f(x, y): return 2*x-y")

            # Store the tree somewhere to survive until the last GC collection
            support.late_deletion(tree)
        """)
        assert_python_ok("-c", code)

    def test_warnings_fini(self):
        # See https://github.com/python/cpython/issues/137384
        code = textwrap.dedent('''
            import asyncio
            from contextvars import ContextVar

            context_loop = ContextVar("context_loop", default=None)
            loop = asyncio.new_event_loop()
            context_loop.set(loop)
        ''')

        assert_python_ok("-c", code)


def setUpModule():
    global enabled, debug
    enabled = gc.isenabled()
    gc.disable()
    assert not gc.isenabled()
    debug = gc.get_debug()
    gc.set_debug(debug & ~gc.DEBUG_LEAK) # this test is supposed to leak
    gc.collect() # Delete 2nd generation garbage


def tearDownModule():
    gc.set_debug(debug)
    # test gc.enable() even if GC is disabled by default
    if verbose:
        print("restoring automatic collection")
    # make sure to always test gc.enable()
    gc.enable()
    assert gc.isenabled()
    if not enabled:
        gc.disable()


if __name__ == "__main__":
    unittest.main()
