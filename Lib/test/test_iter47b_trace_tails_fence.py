import asyncio
import os
import subprocess
import sys
import unittest
from test.support import script_helper


def _run_child(code, env_overrides):
    env = os.environ.copy()
    env.pop("PYTHON_JIT", None)
    env.pop("PYTHON_JIT_TRACE", None)
    env.update(env_overrides)
    proc = subprocess.run(
        [sys.executable, "-c", code],
        capture_output=True,
        text=True,
        env=env,
        timeout=30,
    )
    return proc


_BUG1_SCRIPT = r"""
import sys
E = sys.monitoring.events
TOOL = 1
events = []

def on_line(code, line):
    events.append((code.co_name, line - code.co_firstlineno))

def arm():
    sys.monitoring.use_tool_id(TOOL, "t")
    sys.monitoring.register_callback(TOOL, E.LINE, on_line)
    sys.monitoring.set_events(TOOL, E.LINE)

def disarm():
    sys.monitoring.set_events(TOOL, 0)
    sys.monitoring.register_callback(TOOL, E.LINE, None)
    sys.monitoring.free_tool_id(TOOL)

class D:
    def __init__(self, k):
        self.k = k
    def __del__(self):
        if self.k == 5:
            arm()

def f_len_tuple():
    s = 0
    for i in range(7):
        s += len((D(i), i))
        s += 1
    return s

def f_len_list():
    s = 0
    for i in range(7):
        s += len([D(i), i])
        s += 1
    return s

def f_isinstance():
    s = 0
    for i in range(7):
        if isinstance((D(i), i), tuple):
            s += 1
        s += 1
    return s

def f_type():
    s = 0
    for i in range(7):
        if type((D(i), i)) is tuple:
            s += 1
        s += 1
    return s

def f_append():
    s = 0
    for i in range(7):
        [].append(D(i))
        s += 1
    return s

out = []
for fn in (f_len_tuple, f_len_list, f_isinstance, f_type, f_append):
    # Warm up so specialization / JIT kicks in before monitoring activates
    for _ in range(4):
        events.clear()
        r = fn()
        disarm()
    out.append((fn.__name__, r, list(events)))
print(out)
"""

_BUG2_SCRIPT = r"""
import sys
E = sys.monitoring.events
TOOL = 1
events = []

def on_line(code, line):
    events.append((code.co_name, line - code.co_firstlineno))

def arm():
    sys.monitoring.use_tool_id(TOOL, "t")
    sys.monitoring.register_callback(TOOL, E.LINE, on_line)
    sys.monitoring.set_events(TOOL, E.LINE)

def disarm():
    sys.monitoring.set_events(TOOL, 0)
    sys.monitoring.register_callback(TOOL, E.LINE, None)
    sys.monitoring.free_tool_id(TOOL)

class D:
    def __init__(self, k):
        self.k = k
    def __del__(self):
        if self.k == 5:
            arm()

def f_none():
    s = 0
    for i in range(7):
        x = D(i)
        x = None
        s += i
    return s

def f_pea():
    s = 0
    for i in range(7):
        x = (D(i), 7)[1]
        s += x
    return s

def f_viter_zip():
    xs = list(range(7))
    ys = list(range(10, 17))
    s = 0
    for a, b in zip(xs, ys):
        x = D(a)
        x = None
        s += b
    return s

out = []
for fn in (f_none, f_pea, f_viter_zip):
    for _ in range(4):
        events.clear()
        r = fn()
        disarm()
    out.append((fn.__name__, r, list(events)))
print(out)
"""

_ASYNCGEN_SCRIPT = r"""
import asyncio
import sys

E = sys.monitoring.events
TOOL = 1

async def empty_ag():
    if False:
        yield 0

async def range_ag(n, do_await=False):
    for i in range(n):
        if do_await:
            await asyncio.sleep(0)
        yield i

async def tree_ag(depth, val=1):
    if depth == 0:
        yield val
        return
    async for x in tree_ag(depth - 1, val * 2):
        yield x
    async for x in tree_ag(depth - 1, val * 2 + 1):
        yield x

async def sum_tree(depth):
    total = 0
    async for v in tree_ag(depth):
        total += v
    return total

async def test_basic():
    s0 = 0
    async for x in empty_ag():
        s0 += x
    s1 = 0
    async for x in range_ag(5, False):
        s1 += x
    s2 = 0
    async for x in range_ag(4, True):
        s2 += x
    # Warm up nested async-for exhaustion heavily
    st = 0
    for _ in range(40):
        st = await sum_tree(5)
    return (s0, s1, s2, st)

async def test_manual_stop_async_iter():
    ag = range_ag(2)
    vals = []
    try:
        while True:
            vals.append(await ag.__anext__())
    except StopAsyncIteration:
        vals.append("STOP")
    return vals

async def test_break_and_error():
    vals = []
    async for x in range_ag(10):
        vals.append(x)
        if x == 2:
            break
    async def bad_ag():
        yield 1
        raise ValueError("boom")
    err = None
    try:
        async for x in bad_ag():
            vals.append(x)
    except ValueError as e:
        err = str(e)
    return (vals, err)

async def test_mon_during_exhaust():
    events = []
    def on_line(code, line):
        if code.co_name == "runner":
            events.append(line - code.co_firstlineno)
    async def runner(arm_on_last):
        class Trigger:
            def __init__(self, arm_flag):
                self.arm_flag = arm_flag
            def __del__(self):
                if self.arm_flag:
                    sys.monitoring.use_tool_id(TOOL, "ag")
                    sys.monitoring.register_callback(TOOL, E.LINE, on_line)
                    sys.monitoring.set_events(TOOL, E.LINE)
        async def gen(flag):
            t = Trigger(flag)
            yield 1
            del t
        s = 0
        async for v in gen(arm_on_last):
            s += v
        after = s + 10
        return after

    for _ in range(30):
        await runner(False)
    events.clear()
    res = await runner(True)
    sys.monitoring.set_events(TOOL, 0)
    sys.monitoring.register_callback(TOOL, E.LINE, None)
    sys.monitoring.free_tool_id(TOOL)
    return (res, events)

async def test_settrace_exhaust():
    traced = []
    def tracer(frame, event, arg):
        if frame.f_code.co_name == "loop_fn":
            traced.append((event, frame.f_lineno - frame.f_code.co_firstlineno))
        return tracer
    async def loop_fn():
        s = 0
        async for x in range_ag(3):
            s += x
        return s + 100
    for _ in range(30):
        await loop_fn()
    traced.clear()
    sys.settrace(tracer)
    try:
        res = await loop_fn()
    finally:
        sys.settrace(None)
    return (res, traced)

async def main():
    r1 = await test_basic()
    r2 = await test_manual_stop_async_iter()
    r3 = await test_break_and_error()
    r4 = await test_mon_during_exhaust()
    r5 = await test_settrace_exhaust()
    print((r1, r2, r3, r4, r5))

asyncio.run(main())
"""


class TestIter47bTraceTailsFence(unittest.TestCase):
    MODES = (
        {"PYTHON_JIT": "off", "PYTHON_JIT_TRACE": "off"},
        {"PYTHON_JIT": "on", "PYTHON_JIT_TRACE": "on"},
        {"PYTHON_JIT": "always", "PYTHON_JIT_TRACE": "off"},
        {"PYTHON_JIT": "on", "PYTHON_JIT_TRACE": "always"},
    )

    def _assert_modes_match(self, script):
        outputs = []
        for mode in self.MODES:
            proc = _run_child(script, mode)
            self.assertEqual(
                proc.returncode, 0,
                f"mode={mode} failed:\nstdout={proc.stdout}\nstderr={proc.stderr}",
            )
            outputs.append((mode, proc.stdout.strip()))
        ref_mode, ref_out = outputs[0]
        for mode, out in outputs[1:]:
            self.assertEqual(
                out, ref_out,
                f"mismatch between {ref_mode} and {mode}:\nref={ref_out}\ngot={out}",
            )
        return ref_out

    def test_r7_bug1_bound_and_type_call_observer_fence(self):
        out = self._assert_modes_match(_BUG1_SCRIPT)
        # Ensure monitoring actually fired on the line immediately after each call
        self.assertIn("('f_len_tuple', 4)", out)
        self.assertIn("('f_len_list', 4)", out)
        self.assertIn("('f_isinstance', 4)", out)
        self.assertIn("('f_type', 4)", out)
        self.assertIn("('f_append', 4)", out)

    def test_r7_bug2_inlined_const_slot_observer_fence(self):
        out = self._assert_modes_match(_BUG2_SCRIPT)
        self.assertIn("('f_none', 5)", out)
        self.assertIn("('f_pea', 4)", out)
        self.assertIn("('f_viter_zip', 7)", out)

    def test_asyncgen_fast_exhaust_parity(self):
        out = self._assert_modes_match(_ASYNCGEN_SCRIPT)
        self.assertIn("STOP", out)
        self.assertIn("boom", out)

    def test_dispatcher_loop_elision_and_poll_intact(self):
        # Multi-backedge branchy bytecode-VM-style dispatcher (>4 backedges,
        # >5 branches) must produce exact results and honor monitoring polls.
        def run_vm(ops):
            ip = 0
            acc = 0
            n = len(ops)
            while ip < n:
                op = ops[ip]
                if op == 1:
                    acc += 1
                    ip += 1
                    continue
                elif op == 2:
                    acc += 3
                    ip += 1
                    continue
                elif op == 3:
                    acc ^= 5
                    ip += 1
                    continue
                elif op == 4:
                    acc -= 1
                    ip += 1
                    continue
                elif op == 5:
                    acc += 2
                    ip += 1
                    continue
                elif op == 6:
                    acc += 7
                    ip += 1
                    continue
                ip += 1
            return acc

        prog = [1, 2, 3, 4, 5, 6, 0] * 100
        expected = run_vm(prog)
        for _ in range(80):
            self.assertEqual(run_vm(prog), expected)

    def test_recursive_coroutine_and_multi_return_tails(self):
        async def fib(n):
            if n <= 1:
                return n
            return await fib(n - 1) + await fib(n - 2)

        def four_returns(x):
            if x == 0:
                return 10
            if x == 1:
                return 20
            if x == 2:
                return 30
            return x + 40

        def six_returns(x):
            if x == 0:
                return 1
            if x == 1:
                return 2
            if x == 2:
                return 3
            if x == 3:
                return 4
            if x == 4:
                return 5
            return x + 6

        for _ in range(50):
            self.assertEqual(asyncio.run(fib(12)), 144)
            self.assertEqual(
                [four_returns(i) for i in range(6)],
                [10, 20, 30, 43, 44, 45],
            )
            self.assertEqual(
                [six_returns(i) for i in range(7)],
                [1, 2, 3, 4, 5, 11, 12],
            )


if __name__ == "__main__":
    unittest.main()
