"""Regression tests for Iter 24 JIT soundness issues.

Covers premature reclamation of superseded JIT units and trace OSR counter
slots (_PyTrace_SlotAlloc / _PyTrace_SlotFree) when a C stack-switching fiber
(e.g. greenlet) hides an active _PyEvalActivation and its in-flight JIT frame.
"""

import os
import subprocess
import sys
import unittest


def _run_child(code, *, jit="on", trace="off"):
    env = os.environ.copy()
    env["PYTHON_JIT"] = jit
    env["PYTHON_TRACE"] = trace
    env["PYTHONFAULTHANDLER"] = "1"
    proc = subprocess.run(
        [sys.executable, "-c", code],
        env=env,
        capture_output=True,
        text=True,
        timeout=60,
    )
    return proc


class SuspendedActivationReclaimTests(unittest.TestCase):
    """Superseded JIT units and traces must not be freed while any
    _PyEvalActivation is suspended off tstate->eval_activation."""

    def _assert_repro_passes(self, *, trace):
        code = r"""
import functools
import _testinternalcapi

_suspend = _testinternalcapi.call_with_suspended_activation

def worker(cb, n):
    total = 0
    for i in range(n):
        if i == 1:
            _suspend(cb)
        total += i
    return total

def two_loops(n):
    s = 0
    for i in range(n):
        s += i
    for j in range(n):
        s += j
    return s

def three_loops(n):
    s = 0
    for i in range(n):
        s += i
    for j in range(n):
        s += j
    for k in range(n):
        s += k
    return s

# Warm up so the _suspend(cb) C-call specializes and runs directly inside JIT
# machine code without exiting to the interpreter.
noop = lambda: None
for _ in range(30):
    worker(noop, 5)
assert _testinternalcapi.jit_compile(worker.__code__)

# 1. Recompile via a Python callback while worker's activation is suspended.
dead_during = []
def recompile_py():
    assert _testinternalcapi.jit_compile(worker.__code__)
    dead_during.append(_testinternalcapi.jit_stats()["dead"])

res = worker(recompile_py, 6000)
assert res == 6000 * 5999 // 2, res
assert dead_during and dead_during[0] >= 1, dead_during

# Allocate multiple OSR _PyTraceSlots: previously crashed in _PyTrace_SlotAlloc
# because freed slots on mgr->free_slots were decremented by zombie JIT code.
assert _testinternalcapi.jit_compile(two_loops.__code__)
assert _testinternalcapi.jit_stats()["dead"] == 0, _testinternalcapi.jit_stats()

# 2. Recompile via a C callable (no inner _PyEvalActivation pushed: visible==0).
recompile_c = functools.partial(_testinternalcapi.jit_compile, worker.__code__)
res2 = worker(recompile_c, 6000)
assert res2 == 6000 * 5999 // 2, res2
assert _testinternalcapi.jit_compile(three_loops.__code__)
assert _testinternalcapi.jit_stats()["dead"] == 0, _testinternalcapi.jit_stats()
"""
        proc = _run_child(code, jit="on", trace=trace)
        self.assertEqual(
            proc.returncode,
            0,
            f"trace={trace} failed (rc={proc.returncode}):\n"
            f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}",
        )

    def test_supersede_deferred_while_activation_suspended_trace_off(self):
        self._assert_repro_passes(trace="off")

    def test_supersede_deferred_while_activation_suspended_trace_on(self):
        self._assert_repro_passes(trace="on")

    def test_nested_suspension_and_exception_cleanup(self):
        code = r"""
import _testinternalcapi

_suspend = _testinternalcapi.call_with_suspended_activation

def outer_worker(cb, n):
    acc = 0
    for i in range(n):
        if i == 1:
            _suspend(cb)
        acc += i
    return acc

def inner_worker(cb, n):
    acc = 0
    for i in range(n):
        if i == 1:
            _suspend(cb)
        acc += i
    return acc

def sentinel(n):
    s = 0
    for i in range(n):
        s += i
    for j in range(n):
        s += j
    return s

noop = lambda: None
for _ in range(30):
    outer_worker(noop, 5)
    inner_worker(noop, 5)

assert _testinternalcapi.jit_compile(outer_worker.__code__)
assert _testinternalcapi.jit_compile(inner_worker.__code__)

dead_snapshots = []

def inner_cb():
    assert _testinternalcapi.jit_compile(outer_worker.__code__)
    assert _testinternalcapi.jit_compile(inner_worker.__code__)
    dead_snapshots.append(_testinternalcapi.jit_stats()["dead"])

def outer_cb():
    r = inner_worker(inner_cb, 4000)
    assert r == 4000 * 3999 // 2
    # outer_worker is still suspended, so dead units must remain deferred.
    dead_snapshots.append(_testinternalcapi.jit_stats()["dead"])

res = outer_worker(outer_cb, 4000)
assert res == 4000 * 3999 // 2
assert len(dead_snapshots) == 2
assert dead_snapshots[0] >= 2, dead_snapshots
assert dead_snapshots[1] >= 1, dead_snapshots

# Verify exception unwinding across suspended activation keeps accounting balanced.
def boom():
    raise RuntimeError("expected boom")

try:
    outer_worker(boom, 10)
except RuntimeError as exc:
    assert str(exc) == "expected boom"
else:
    raise AssertionError("RuntimeError was not raised")

assert _testinternalcapi.jit_compile(sentinel.__code__)
assert _testinternalcapi.jit_stats()["dead"] == 0, _testinternalcapi.jit_stats()
"""
        proc = _run_child(code, jit="on", trace="off")
        self.assertEqual(
            proc.returncode,
            0,
            f"rc={proc.returncode}:\nstdout:\n{proc.stdout}\nstderr:\n{proc.stderr}",
        )

    def test_natural_stale_recompile_while_suspended(self):
        """Trigger a natural mark_stale -> Jump.Warm recompile (no jit_compile)
        while another invocation of the same function is suspended in JIT code."""
        code = r"""
import _testinternalcapi

_suspend = _testinternalcapi.call_with_suspended_activation

def poly_worker(cb, x, n):
    total = 0
    for i in range(n):
        if i == 1 and cb is not None:
            _suspend(cb)
        y = x + 1
        total += i + int(y)
    return total

def after_loops(n):
    a = 0
    for i in range(n):
        a += i
    for j in range(n):
        a += j
    return a

noop = lambda: None
# Warm up with int x so Binary.Int specializes and poly_worker compiles.
for _ in range(80):
    poly_worker(noop, 1, 20)

def trigger_stale_and_recompile():
    # Switch x to float so Binary.Int deopts -> mark_stale -> recompiles via
    # Jump.Warm while the outer poly_worker frame is suspended inside old unit.
    for _ in range(80):
        poly_worker(None, 1.5, 40)

res = poly_worker(trigger_stale_and_recompile, 1, 6000)
assert res == 6000 * 5999 // 2 + 6000 * 2, res
for _ in range(80):
    after_loops(20)
assert _testinternalcapi.jit_stats()["dead"] == 0, _testinternalcapi.jit_stats()
"""
        for trace in ("off", "on"):
            with self.subTest(trace=trace):
                proc = _run_child(code, jit="on", trace=trace)
                self.assertEqual(
                    proc.returncode,
                    0,
                    f"trace={trace} rc={proc.returncode}:\n"
                    f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}",
                )


if __name__ == "__main__":
    unittest.main()
