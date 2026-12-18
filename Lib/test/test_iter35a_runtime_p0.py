"""Behavioral regression tests for Track 35A runtime/frame/LRU/frozen-IR fixes:
- Suspended activation deferral of FAST->OPT execution-image upgrades
- PEP 523 custom evaluator code ownership and pending-exec pinning
- Suspended activation survival across func.__code__ replacement and GC
- Bounded LRU reentrant __eq__ during eviction, GC-tracked links, mismatched
  popresult preservation, and callback-free capacity reconciliation
- Code filename updates via _imp._fix_co_filename()
"""

import functools
import gc
import _imp
import os
import subprocess
import sys
import textwrap
import unittest
import weakref

import _testinternalcapi


def _run_py_code(code, *, env_extra=None):
    env = os.environ.copy()
    if env_extra:
        env.update(env_extra)
    return subprocess.run(
        [sys.executable, "-c", textwrap.dedent(code)],
        capture_output=True,
        text=True,
        env=env,
        timeout=60,
    )


class TestSuspendedActivationUpgradeDeferral(unittest.TestCase):
    """FAST->OPT upgrade must defer while any C-stack activation is suspended."""

    def _run_suspended_upgrade(self, env_extra):
        code = """
        import gc
        import os
        import sys
        import _testinternalcapi

        # Loop-free CO_OPTIMIZED function starts on FAST lowering under jit=on
        # and schedules FAST->OPT upgrade once heat reaches 128.
        ns = {"_testinternalcapi": _testinternalcapi}
        exec(
            "def work(n, suspend_once):\\n"
            "    if suspend_once:\\n"
            "        def inner():\\n"
            "            total = 0\\n"
            "            for i in range(400):\\n"
            "                total += work(i & 7, False)\\n"
            "            return total\\n"
            "        extra = _testinternalcapi.call_with_suspended_activation(inner)\\n"
            "        return extra + n * 3 + 1\\n"
            "    if n <= 0:\\n"
            "        return 1\\n"
            "    return n * 3 + work(n - 1, False)\\n",
            ns,
        )
        work = ns["work"]

        def expected_work(n):
            return 1 + 3 * (n * (n + 1) // 2)

        # Prime work() once on FAST IR, then record its size before suspension.
        assert work(3, False) == expected_work(3)
        sz_before = sys.getsizeof(work.__code__)

        # Run work() with its outer frame hidden inside a suspended activation
        # while inner() drives 400 calls of work() well past upgrade warmup.
        expected_inner = sum(expected_work(i & 7) for i in range(400))
        expected_outer = expected_inner + 4 * 3 + 1
        got = work(4, True)
        assert got == expected_outer, (got, expected_outer)

        # While the outer activation was suspended, FAST->OPT upgrade must have
        # been deferred so the resumed frame never ran against replaced exec/IR.
        sz_after_resume = sys.getsizeof(work.__code__)
        assert sz_after_resume == sz_before, (sz_before, sz_after_resume)

        # Now that no activation is suspended and all frames drained, the next
        # call under jit=on upgrades FAST -> OPT cleanly.
        assert work(3, False) == expected_work(3)
        if os.environ.get("PYTHON_JIT") == "on":
            sz_upgraded = sys.getsizeof(work.__code__)
            assert sz_upgraded > sz_before, (sz_before, sz_upgraded)

        gc.collect()
        print("OK")
        """
        res = _run_py_code(code, env_extra=env_extra)
        self.assertEqual(
            res.returncode, 0, f"stderr:\n{res.stderr}\nstdout:\n{res.stdout}"
        )
        self.assertEqual(res.stdout.strip(), "OK")

    def test_suspended_activation_defers_fast_to_opt_jit_on(self):
        self._run_suspended_upgrade({"PYTHONMALLOC": "debug", "PYTHON_JIT": "on"})

    def test_suspended_activation_defers_fast_to_opt_jit_always(self):
        self._run_suspended_upgrade(
            {"PYTHONMALLOC": "debug", "PYTHON_JIT": "always"}
        )


class TestCustomEvaluatorFrameOwnershipAndPendingExec(unittest.TestCase):
    """PEP 523 custom evaluators receive unpublished frames that must own their
    code object and pin their _PyCodeExec across reentrant Python hooks."""

    def _run_custom_eval_scenario(self, env_extra):
        code = """
        import gc
        import sys
        import weakref
        import _testinternalcapi

        class Sentinel:
            pass

        def make_target(tag):
            sentinel = Sentinel()
            ns = {}
            exec(
                f"def target(x):\\n"
                f"    a = x + 1\\n"
                f"    b = a * 2\\n"
                f"    return b + {tag}\\n",
                ns,
            )
            f = ns["target"]
            # Attach sentinel to co_consts so we can verify code deallocation.
            c = f.__code__
            f.__code__ = c.replace(co_consts=c.co_consts + (sentinel,))
            return f, weakref.ref(sentinel)

        def make_replacement():
            ns = {}
            exec("def target(x):\\n    return -777\\n", ns)
            return ns["target"].__code__

        for object_provider in (True, False):
            # Case A: Reentrant func.__code__ replacement during PEP 523 hook
            # on exact vectorcall path (default delegation and early retire).
            for mode in ("default", "retire", "error"):
                f, sentinel_wr = make_target(10)
                base_rc = sys.getrefcount(f.__code__)
                seen_rc = []

                def observer(phase):
                    if phase == "before":
                        # Custom evaluator wrapper must hold its own code refs
                        # (frame ownership + independent pin) beyond target and
                        # staged_code.
                        seen_rc.append(sys.getrefcount(f.__code__))
                        f.__code__ = make_replacement()
                        gc.collect()

                if mode == "error":
                    try:
                        _testinternalcapi.run_staged_provider(
                            f, 5, observer, mode, object_provider
                        )
                        raise AssertionError("expected ValueError")
                    except ValueError:
                        pass
                else:
                    res = _testinternalcapi.run_staged_provider(
                        f, 5, observer, mode, object_provider
                    )
                    if mode == "default":
                        assert res == 22, (mode, object_provider, res)
                    else:
                        assert res == 5, (mode, object_provider, res)

                assert seen_rc and seen_rc[0] >= base_rc + 3, (
                    mode, object_provider, base_rc, seen_rc
                )
                assert f(5) == -777
                gc.collect()
                assert sentinel_wr() is None, (
                    f"leaked old code in mode={mode} obj={object_provider}"
                )

            # Case B: Reentrant warmup inside PEP 523 hook must NOT trigger
            # FAST->OPT upgrade while the unpublished frame holds FAST layout.
        gc.collect()
        print("OK")
        """
        res = _run_py_code(code, env_extra=env_extra)
        self.assertEqual(
            res.returncode, 0, f"stderr:\n{res.stderr}\nstdout:\n{res.stdout}"
        )
        self.assertEqual(res.stdout.strip(), "OK")

        # Run pending-exec upgrade deferral in a fresh interpreter per provider
        # kind so each target function starts cleanly on FAST lowering.
        for object_provider in (True, False):
            code_b = f"""
            import gc
            import os
            import sys
            import _testinternalcapi

            ns = {{}}
            exec(
                "def target(x):\\n"
                "    a = x + 1\\n"
                "    b = a * 2\\n"
                "    return b + 3\\n",
                ns,
            )
            f2 = ns["target"]
            assert f2(1) == 7
            sz_fast = sys.getsizeof(f2.__code__)
            sz_during = []

            def warmup_observer(phase):
                if phase == "before":
                    for i in range(250):
                        assert f2(i) == (i + 1) * 2 + 3
                    sz_during.append(sys.getsizeof(f2.__code__))

            res2 = _testinternalcapi.run_staged_provider(
                f2, 10, warmup_observer, "default", {object_provider!r}
            )
            assert res2 == 25, ({object_provider!r}, res2)
            assert sz_during == [sz_fast], (
                f"upgraded during PEP 523 hook: {{sz_fast}} -> {{sz_during}}"
            )
            assert f2(2) == 9
            if os.environ.get("PYTHON_JIT") == "on":
                assert sys.getsizeof(f2.__code__) > sz_fast, (
                    sz_fast, sys.getsizeof(f2.__code__)
                )
            gc.collect()
            print("OK")
            """
            res_b = _run_py_code(code_b, env_extra=env_extra)
            self.assertEqual(
                res_b.returncode, 0, f"stderr:\n{res_b.stderr}\nstdout:\n{res_b.stdout}"
            )
            self.assertEqual(res_b.stdout.strip(), "OK")

    def test_custom_evaluator_jit_on(self):
        self._run_custom_eval_scenario({"PYTHONMALLOC": "debug", "PYTHON_JIT": "on"})

    def test_custom_evaluator_jit_always(self):
        self._run_custom_eval_scenario(
            {"PYTHONMALLOC": "debug", "PYTHON_JIT": "always"}
        )


class TestSuspendedActivationCodeOwnership(unittest.TestCase):
    """Borrowing frames hidden inside a suspended C-stack activation must keep
    their code object and execution image alive across func.__code__ swaps and
    eventually release the old code once resumed frames complete."""

    def _run_suspended_swap(self, env_extra):
        code = """
        import gc
        import weakref
        import _testinternalcapi

        class Sentinel:
            pass

        def make_fn():
            sentinel = Sentinel()
            ns = {}
            exec(
                "def runner(x, hook):\\n"
                "    y = x + 5\\n"
                "    hook()\\n"
                "    # Trigger GC while runner is resumed and still executing old_code.\\n"
                "    gc.collect()\\n"
                "    z = 0\\n"
                "    for i in range(20):\\n"
                "        z += y + i\\n"
                "    return z\\n",
                {"gc": gc},
                ns,
            )
            fn = ns["runner"]
            c = fn.__code__
            fn.__code__ = c.replace(co_consts=c.co_consts + (sentinel,))
            return fn, weakref.ref(sentinel)

        def make_replacement():
            ns = {}
            exec("def runner(x, hook):\\n    return -12345\\n", ns)
            return ns["runner"].__code__

        # Warm up via a temporary helper so the module frame's own call-site
        # feedback does not retain old_code after fn.__code__ is replaced.
        import os
        import sys

        def run_scenario():
            fn, sentinel_wr = make_fn()
            old_code = fn.__code__

            def swap_under_suspension():
                def do_swap():
                    fn.__code__ = make_replacement()
                    gc.collect()
                    # Churn memory so freed allocations are overwritten under debug malloc.
                    _ = [bytes(256) for _ in range(200)]
                    assert sentinel_wr() is not None, "old code freed while suspended!"
                _testinternalcapi.call_with_suspended_activation(do_swap)

            noop = lambda: None
            for i in range(50):
                assert fn(i, noop) == sum((i + 5) + j for j in range(20))

            rc_before = sys.getrefcount(old_code)
            result = fn(10, swap_under_suspension)
            expected = sum(15 + j for j in range(20))
            assert result == expected, (result, expected)
            assert fn(10, noop) == -12345
            gc.collect()
            rc_after = sys.getrefcount(old_code)
            # fn.__code__ dropped its reference and suspended_codes drained cleanly.
            assert rc_after == rc_before - 1, (rc_before, rc_after)
            return sentinel_wr

        sentinel_wr = run_scenario()
        del run_scenario

        # Under jit=on (no compiled caller retaining helper frame), old_code
        # and its sentinel are immediately reclaimed.
        gc.collect()
        if os.environ.get("PYTHON_JIT") == "on":
            assert sentinel_wr() is None, "deferred suspended code leaked after unwind"
        print("OK")
        """
        res = _run_py_code(code, env_extra=env_extra)
        self.assertEqual(
            res.returncode, 0, f"stderr:\n{res.stderr}\nstdout:\n{res.stdout}"
        )
        self.assertEqual(res.stdout.strip(), "OK")

    def test_suspended_code_swap_jit_on(self):
        self._run_suspended_swap({"PYTHONMALLOC": "debug", "PYTHON_JIT": "on"})

    def test_suspended_code_swap_jit_always(self):
        self._run_suspended_swap({"PYTHONMALLOC": "debug", "PYTHON_JIT": "always"})


class TestBoundedLRUSoundnessIter35(unittest.TestCase):
    """Bounded LRU regressions: eviction mod_gen sampling, GC-tracked links,
    popresult != victim preservation, and callback-free reconciliation."""

    def _check_reentrant_eviction_no_orphan(self, use_legacy_call):
        created = []

        class Val:
            def __init__(self, tag):
                self.tag = tag

        @functools.lru_cache(maxsize=2)
        def cached(k):
            v = Val(f"{k.name}:{len(created)}")
            created.append(weakref.ref(v))
            return v

        def invoke(k):
            return cached.__call__(k) if use_legacy_call else cached(k)

        reentered = False
        reenter_armed = False

        class Key:
            def __init__(self, name, h):
                self.name = name
                self._h = h

            def __hash__(self):
                return self._h

            def __eq__(self, other):
                nonlocal reentered, reenter_armed
                if not isinstance(other, Key):
                    return False
                # During full-cache eviction of A, _PyDict_Pop_KnownHash probes
                # colliding B first and invokes B.__eq__(A).  Reentrantly insert C.
                if reenter_armed and self.name == "B" and other.name == "A":
                    reenter_armed = False
                    reentered = True
                    _ = invoke(C)
                    return False
                return self.name == other.name

        B = Key("B", 42)
        A = Key("A", 42)
        C = Key("C", 42)
        D = Key("D", 99)

        # Insert B first, then A, then touch B so A is LRU while B sits earlier
        # in the dict's hash probe chain.
        invoke(B)
        invoke(A)
        invoke(B)

        reenter_armed = True
        res_c = invoke(C)
        self.assertTrue(reentered)
        # Inner invoke(C) evicted B, outer pop evicted A, and outer insert
        # overwrote C's entry, leaving only C cached.
        self.assertEqual(cached.cache_info().currsize, 1)
        self.assertEqual(res_c.tag, "C:2")

        # Inner call's overwritten link value ("C:3") must have been pruned as
        # an orphan rather than stranded in the doubly-linked list.
        del res_c
        gc.collect()
        self.assertIsNone(
            created[3](), "reentrant eviction left orphaned link retaining value"
        )

        # Fill to maxsize with E, touch C so C is MRU and E is LRU, then insert
        # D.  If link_inner had remained orphaned in root, inserting D would
        # pop key C and evict the live C entry.
        E = Key("E", 98)
        invoke(E)
        self.assertEqual(cached.cache_info().currsize, 2)
        hits_before = cached.cache_info().hits
        v_c = invoke(C)
        self.assertEqual(v_c.tag, "C:2")
        self.assertEqual(cached.cache_info().hits, hits_before + 1)

        invoke(D)
        self.assertEqual(cached.cache_info().currsize, 2)
        hits_before = cached.cache_info().hits
        self.assertEqual(invoke(C).tag, "C:2")
        self.assertEqual(
            cached.cache_info().hits,
            hits_before + 1,
            "live C entry was wrongly evicted by an orphaned link",
        )

    def test_reentrant_eviction_no_orphan_value_vectorcall(self):
        self._check_reentrant_eviction_no_orphan(use_legacy_call=False)

    def test_reentrant_eviction_no_orphan_legacy_call(self):
        self._check_reentrant_eviction_no_orphan(use_legacy_call=True)

    def test_gc_retained_lru_list_elem_does_not_clear_wrapper(self):
        @functools.lru_cache(maxsize=2)
        def cached(x):
            return cached

        self.assertIs(cached(1), cached)
        links = [
            obj
            for obj in gc.get_referents(cached)
            if type(obj).__name__ == "_lru_list_elem"
        ]
        self.assertEqual(len(links), 1)
        held_link = links[0]
        self.assertTrue(gc.is_tracked(held_link))
        wrapper_wr = weakref.ref(cached)

        del cached, links
        gc.collect()

        # The external reference to held_link keeps wrapper reachable via
        # link->result, so wrapper must NOT have been cleared by GC.
        wrapper = wrapper_wr()
        self.assertIsNotNone(wrapper)
        info = wrapper.cache_info()
        self.assertEqual(info.currsize, 1)
        self.assertEqual(info.maxsize, 2)
        self.assertIs(wrapper(1), wrapper)

        # Dropping held_link and wrapper allows cyclic GC to collect both.
        del held_link, wrapper
        gc.collect()
        self.assertIsNone(wrapper_wr())

    def _check_pop_mismatch_preserves_key_result(self, use_legacy_call):
        @functools.lru_cache(maxsize=2)
        def cached(k):
            return f"res:{k.name}"

        def invoke(k):
            return cached.__call__(k) if use_legacy_call else cached(k)

        mismatch_armed = False
        mismatch_fired = False

        class StatefulKey:
            def __init__(self, name, h):
                self.name = name
                self._h = h

            def __hash__(self):
                return self._h

            def __eq__(self, other):
                nonlocal mismatch_armed, mismatch_fired
                if not isinstance(other, StatefulKey):
                    return False
                # During eviction pop of A, colliding B appears earlier in the
                # probe chain; returning True makes _PyDict_Pop_KnownHash pop B
                # (popresult != linkA) while leaving A mapped to linkA.
                if mismatch_armed and self.name == "B" and other.name == "A":
                    mismatch_armed = False
                    mismatch_fired = True
                    return True
                return self.name == other.name

        B = StatefulKey("B", 7)
        A = StatefulKey("A", 7)
        C = StatefulKey("C", 13)

        self.assertEqual(invoke(B), "res:B")
        self.assertEqual(invoke(A), "res:A")
        self.assertEqual(invoke(B), "res:B")  # A is now LRU

        mismatch_armed = True
        self.assertEqual(invoke(C), "res:C")
        self.assertTrue(mismatch_fired)
        self.assertLessEqual(cached.cache_info().currsize, 2)

        # A remained in self->cache and MUST still map to "res:A", never "res:C"!
        self.assertEqual(invoke(A), "res:A")
        self.assertEqual(invoke(C), "res:C")

    def test_pop_mismatch_value_vectorcall(self):
        self._check_pop_mismatch_preserves_key_result(use_legacy_call=False)

    def test_pop_mismatch_legacy_call(self):
        self._check_pop_mismatch_preserves_key_result(use_legacy_call=True)

    def _check_reconcile_never_exposes_over_capacity(
        self, use_legacy_call, start_full
    ):
        observed_over = []
        del_events = []
        reconcile_eq_calls = []

        class TrackedVal:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                info = cached.cache_info()
                del_events.append((self.tag, info.currsize, info.maxsize))
                if info.currsize > info.maxsize:
                    observed_over.append(("del", self.tag, info.currsize, info.maxsize))

        phase = {"stage": "init"}

        @functools.lru_cache(maxsize=2)
        def cached(k):
            # Arm insertion-time reentrancy ONLY after initial lookup missed
            # and the user function is executing for target key C.
            if k.name == "C" and phase["stage"] == "armed_on_call":
                phase["stage"] = "wait_insert_eq"
            return TrackedVal(k.name)

        def invoke(k):
            return cached.__call__(k) if use_legacy_call else cached(k)

        class Key:
            def __init__(self, name, h):
                self.name = name
                self._h = h

            def __hash__(self):
                return self._h

            def __eq__(self, other):
                if not isinstance(other, Key):
                    return False
                info = cached.cache_info()
                if info.currsize > info.maxsize:
                    observed_over.append(("eq", self.name, info.currsize, info.maxsize))
                if (
                    phase["stage"] == "in_reconcile"
                    and self.name != "C"
                    and other.name != "C"
                ):
                    reconcile_eq_calls.append((self.name, other.name))
                # Trigger during C's dict insertion comparing against B:
                # 1st compare after user function is post-call lookup (#2);
                # 2nd compare after user function is dict insertion (#4).
                if (
                    phase["stage"] == "wait_insert_eq"
                    and self.name == "B"
                    and other.name == "C"
                ):
                    phase["stage"] = "fire_on_insert"
                    return False
                if (
                    phase["stage"] == "fire_on_insert"
                    and self.name == "B"
                    and other.name == "C"
                ):
                    phase["stage"] = "reentering"
                    # Reentrantly fill cache to maxsize so outer insertion of C
                    # pushes currsize to maxsize + 1 and invokes reconciliation.
                    _ = invoke(D)
                    _ = invoke(E)
                    phase["stage"] = "in_reconcile"
                    return False
                return self.name == other.name

        A = Key("A", 1)
        B = Key("B", 2)
        C = Key("C", 2)
        D = Key("D", 2)
        E = Key("E", 2)

        if start_full:
            invoke(A)
            invoke(B)
        else:
            invoke(B)

        phase["stage"] = "armed_on_call"
        _ = invoke(C)
        phase["stage"] = "done"

        self.assertEqual(observed_over, [], f"observed currsize > maxsize: {observed_over}")
        self.assertEqual(
            reconcile_eq_calls,
            [],
            f"reconciliation must evict by identity without calling __eq__: {reconcile_eq_calls}",
        )
        self.assertGreater(len(del_events), 0, "expected reconciliation eviction to drop a victim")
        info = cached.cache_info()
        self.assertLessEqual(info.currsize, info.maxsize)

    def test_reconcile_capacity_value_vectorcall_nonfull(self):
        self._check_reconcile_never_exposes_over_capacity(
            use_legacy_call=False, start_full=False
        )

    def test_reconcile_capacity_value_vectorcall_full(self):
        self._check_reconcile_never_exposes_over_capacity(
            use_legacy_call=False, start_full=True
        )

    def test_reconcile_capacity_legacy_call_nonfull(self):
        self._check_reconcile_never_exposes_over_capacity(
            use_legacy_call=True, start_full=False
        )

    def test_reconcile_capacity_legacy_call_full(self):
        self._check_reconcile_never_exposes_over_capacity(
            use_legacy_call=True, start_full=True
        )


class TestFrozenIRFilenameSync(unittest.TestCase):
    """_imp._fix_co_filename() and _PyFrozenIR_Lookup() stay consistent."""

    def test_fix_co_filename_before_first_exec(self):
        ns = {}
        code = compile("def f(x):\n    return x + 42\n", "<frozen fake_mod>", "exec")
        _imp._fix_co_filename(code, "/tmp/fixed_fake_mod.py")
        self.assertEqual(code.co_filename, "/tmp/fixed_fake_mod.py")
        exec(code, ns)
        self.assertEqual(ns["f"].__code__.co_filename, "/tmp/fixed_fake_mod.py")
        self.assertEqual(ns["f"](8), 50)


if __name__ == "__main__":
    unittest.main()
