"""Regression tests for PyJIT Iter 103 / Round-47 runtime, memory, GC, and JIT
fixes (R47-O07, R47-O08, R47-O10, R47-O11) and compiler hygiene invariants.
"""

import gc
import os
import subprocess
import sys
import unittest
import weakref


def _run_subprocess(code, timeout=30):
    env = os.environ.copy()
    return subprocess.run(
        [sys.executable, "-c", code],
        capture_output=True,
        text=True,
        timeout=timeout,
        env=env,
    )


class TestR47O10ElementTreeXMLParserGC(unittest.TestCase):
    """R47-O10: XMLParser must not visit elementtree_module (gh-111784)."""

    def test_xmlparser_cycle_alive_at_shutdown(self):
        code = """
import xml.etree.ElementTree as ET

class Box:
    pass

b = Box()
p = ET.XMLParser()
b.p = p
p.entity["self"] = b
print("ready")
"""
        proc = _run_subprocess(code)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "ready")

    def test_xmlparser_global_and_cycle_after_module_removal(self):
        code = """
import gc, sys
import xml.etree.ElementTree as ET

class Box:
    pass

parsers = []
for _ in range(5):
    b = Box()
    p = ET.XMLParser()
    b.p = p
    p.entity["self"] = b
    parsers.append((b, p))

del parsers
gc.collect()

# Keep one cyclic parser alive across module removal and interpreter shutdown
b2 = Box()
p2 = ET.XMLParser()
b2.p = p2
p2.entity["self"] = b2
sys.modules.pop("_elementtree", None)
print("ok")
"""
        proc = _run_subprocess(code)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "ok")

    def test_xmlparser_cyclic_gc_in_process(self):
        import xml.etree.ElementTree as ET

        class Box:
            pass

        refs = []
        for _ in range(10):
            b = Box()
            p = ET.XMLParser()
            b.p = p
            p.entity["self"] = b
            refs.append(weakref.ref(b))
            del b, p
        gc.collect()
        self.assertTrue(all(r() is None for r in refs))


class TestR47O08ThpPartialMprotect(unittest.TestCase):
    """R47-O08: failed 2 MiB THP mprotect(RW) must restore RX on live pages."""

    @unittest.skipUnless(
        sys.platform == "linux" and os.path.exists("/proc/self/status"),
        "Linux /proc/self/status + RLIMIT_DATA test",
    )
    def test_thp_promotion_rlimit_data_failure_preserves_rx(self):
        code = """
import resource

def vmdata():
    with open("/proc/self/status") as f:
        for line in f:
            if line.startswith("VmData:"):
                return int(line.split()[1]) * 1024
    return 0

LIM = resource.RLIMIT_DATA
_, hard = resource.getrlimit(LIM)
body = "\\n".join(f"    t += (x * {i+1}) ^ (t >> 3)" for i in range(80))
fns = []
for n in range(35):
    ns = {}
    exec(f"def f(x):\\n    t = {n}\\n{body}\\n    return t", ns)
    fns.append(ns["f"])

def calc_expected(n, x):
    t = n
    for i in range(80):
        t += (x * (i + 1)) ^ (t >> 3)
    return t

expected = [calc_expected(n, 3) for n in range(35)]
for idx, f in enumerate(fns):
    cur = vmdata()
    try:
        resource.setrlimit(LIM, (cur + 1500 * 1024, hard))
        for _ in range(10):
            assert f(3) == expected[idx]
    except MemoryError:
        pass
    finally:
        resource.setrlimit(LIM, (hard, hard))
    for j, g in enumerate(fns[:idx + 1]):
        assert g(3) == expected[j]
print("survived")
"""
        proc = _run_subprocess(code, timeout=60)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "survived")


class TestR47O11MlockJitPageFree(unittest.TestCase):
    """R47-O11: freeing mlock()'d JIT slab/whole pages must not abort."""

    @unittest.skipUnless(
        sys.platform == "linux" and os.path.exists("/proc/self/maps"),
        "Linux /proc/self/maps + mlock test",
    )
    def test_mlocked_jit_code_pages_free_and_reuse(self):
        code = """
import ctypes, gc

libc = ctypes.CDLL(None, use_errno=True)
libc.mlock.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
libc.mlock.restype = ctypes.c_int

def rx_ranges():
    out = set()
    with open("/proc/self/maps") as f:
        for line in f:
            p = line.split()
            if len(p) == 5 and p[4] == "0" and p[1] == "r-xp":
                lo, hi = (int(x, 16) for x in p[0].split("-"))
                out.add((lo, hi))
    return out

before = rx_ranges()
ns = {}
body = "\\n".join(f"    x = (x * 3 + {j}) ^ (x >> 1)" for j in range(400))
exec(f"def big(x):\\n{body}\\n    return x", ns)
for _ in range(300):
    ns["big"](1)
# Also allocate smaller slab-resident JIT functions
for k in range(20):
    exec(f"def small_{k}(x): return x * {k + 1} + {k}", ns)
    for _ in range(300):
        ns[f"small_{k}"](k)
after = rx_ranges()
for lo, hi in sorted(after - before):
    libc.mlock(hi - 4096, 4096)
    libc.mlock(lo, 4096)

ns.clear()
gc.collect()

# Compile and run new JIT functions to verify reservation remains reusable
ns2 = {}
exec(f"def big2(x):\\n{body}\\n    return x", ns2)
res = None
for _ in range(300):
    res = ns2["big2"](2)
assert isinstance(res, int)
print("done")
"""
        proc = _run_subprocess(code, timeout=60)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "done")


@unittest.skipUnless(hasattr(os, "fork"), "requires os.fork")
class TestR47O07ForkVanishedThreadFinalizers(unittest.TestCase):
    """R47-O07: fork() child must abandon vanished parent threads' finalizer queues."""

    def test_fork_child_does_not_run_parent_thread_waiting_finalizers(self):
        code = """
import gc, os, threading, warnings, weakref

entered, release = threading.Event(), threading.Event()
parent = os.getpid()

class Blocker:
    def __del__(self):
        entered.set()
        release.wait()

class Witness:
    def __init__(self, tag):
        self.tag = tag
    def __del__(self):
        who = b"parent" if os.getpid() == parent else b"CHILD"
        os.write(1, b"Witness(" + self.tag + b"):" + who + b"\\n")

class RefTarget:
    pass

def on_wr(_ref):
    who = b"parent" if os.getpid() == parent else b"CHILD"
    os.write(1, b"Weakref:" + who + b"\\n")

holder = []
def work():
    rt = RefTarget()
    holder.append(weakref.ref(rt, on_wr))
    x = [Witness(b"1"), Witness(b"2"), rt, Blocker()]
    del x, rt

t = threading.Thread(target=work)
t.start()
assert entered.wait(timeout=10.0)
with warnings.catch_warnings():
    warnings.simplefilter("ignore", DeprecationWarning)
    pid = os.fork()
if pid == 0:
    try:
        # Exercise child evaluator, GC, and child's own finalizers
        child_ran = []
        class ChildObj:
            def __del__(self):
                child_ran.append(1)
        c = ChildObj()
        del c
        gc.collect()
        for _ in range(10000):
            pass
        assert child_ran == [1]
        os.write(1, b"ChildOwn:ok\\n")
    finally:
        os._exit(0)
_, status = os.waitpid(pid, 0)
assert status == 0, status
release.set()
t.join(timeout=10.0)
"""
        proc = _run_subprocess(code, timeout=30)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        lines = [line.strip() for line in proc.stdout.splitlines() if line.strip()]
        self.assertNotIn("Witness(1):CHILD", lines)
        self.assertNotIn("Witness(2):CHILD", lines)
        self.assertNotIn("Weakref:CHILD", lines)
        self.assertIn("ChildOwn:ok", lines)
        self.assertIn("Witness(1):parent", lines)
        self.assertIn("Witness(2):parent", lines)
        self.assertIn("Weakref:parent", lines)


class TestCompilerHygieneInvariants(unittest.TestCase):
    """Defensive Notes #1 & #2: translate_test_branch lazy edge & inline raise mask."""

    def test_fused_test_branch_sharing_handler_with_lazy_unpack(self):
        class BadCmp:
            def __lt__(self, other):
                raise ValueError("cmp_boom")

        n = 120
        names = ", ".join(f"v{i}" for i in range(n - 1))
        ns = {}
        exec(
            f"def f(mode, a, b, d, z, it):\n"
            f"    try:\n"
            f"        if mode == 0:\n"
            f"            d[[i for i in z][0]], {names} = it\n"
            f"            return v0 + v{n - 2}\n"
            f"        if a < b:\n"
            f"            return 1\n"
            f"        if a in b:\n"
            f"            return 2\n"
            f"        return 3\n"
            f"    except (ValueError, TypeError) as e:\n"
            f"        return type(e).__name__\n",
            ns,
        )
        f = ns["f"]
        seq = list(range(n))
        for _ in range(50):
            self.assertEqual(f(0, 1, 2, {}, [0], seq), n)
            self.assertEqual(f(0, 1, 2, {}, None, seq), "TypeError")
            self.assertEqual(f(1, 1, 2, {}, [0], seq), 1)
            self.assertEqual(f(1, BadCmp(), 2, {}, [0], seq), "ValueError")
            self.assertEqual(f(1, 500, 123, {}, [0], seq), "TypeError")

    def test_inlined_callee_raise_block_preserves_slot_finalizer_state(self):
        finalized = []

        class Tracked:
            def __init__(self, k):
                self.k = k

            def __del__(self):
                finalized.append(self.k)

        def callee(seq, idx, k):
            obj = Tracked(k)
            val = seq[idx]
            return val + obj.k

        def caller(seq, idx, n):
            total = 0
            for i in range(n):
                try:
                    total += callee(seq, idx, i)
                except IndexError:
                    total -= 1
            return total

        data = [10, 20, 30]
        # Warm up both normal and raising paths so Method JIT inlines callee
        # with a cold raise cleanup block.
        self.assertEqual(caller(data, 1, 300), 300 * 20 + 300 * 299 // 2)
        self.assertEqual(caller(data, 99, 10), -10)
        self.assertEqual(caller(data, 0, 50), 50 * 10 + 50 * 49 // 2)
        gc.collect()
        self.assertEqual(len(finalized), 360)


if __name__ == "__main__":
    unittest.main()
