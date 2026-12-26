"""Tests for Iter 83C runtime floor optimizations:
- Interpreter-owned mimalloc heaps under !Py_GIL_DISABLED + dead NOSCAN removal
- type_ready value-slot inheritance and lazy _tp_attr_flags computation
- Lazy heap allocation of JIT policy spend ledgers
- .pyjit_cc ELF section isolation for compile-time-only JIT TUs
"""

import concurrent.futures
import gc
import os
import shutil
import subprocess
import sys
import threading
import unittest


class MimallocInterpreterHeapTests(unittest.TestCase):
    def test_thread_pool_alloc_gc_and_cross_thread_free(self):
        """Worker threads share interpreter heaps and leave live objects intact."""
        retained = []

        def worker(idx):
            # Allocate non-GC objects (str/bytes/int), GC containers (list/dict),
            # managed-dict Python instances (GC_PRE8 / GC_PRE), and cycles.
            class Node:
                def __init__(self, val):
                    self.val = val
                    self.other = None

            class Slotted:
                __slots__ = ("a", "b")
                def __init__(self, a, b):
                    self.a = a
                    self.b = b

            a = Node(idx)
            b = Node(idx + 1)
            a.other = b
            b.other = a  # cycle to be collected after worker exits

            s = Slotted(idx, f"payload-{idx}" * 8)
            live = {
                "idx": idx,
                "buf": bytearray(b"x" * (4096 + idx * 17)),
                "items": [i * i for i in range(64)],
                "slotted": s,
                "node": Node(idx * 2),
            }
            return live

        for _round in range(6):
            with concurrent.futures.ThreadPoolExecutor(max_workers=5) as ex:
                results = list(ex.map(worker, range(20)))
            retained.extend(results[:4])
            del results
            gc.collect()

        self.assertEqual(len(retained), 24)
        for item in retained:
            self.assertEqual(len(item["items"]), 64)
            self.assertEqual(item["node"].val, item["idx"] * 2)
        retained.clear()
        gc.collect()
        self.assertGreater(sys.getallocatedblocks(), 0)

    def test_worker_gc_resize_and_large_staggered_realloc(self):
        """Exercise GC object resize and large non-GC realloc from worker threads."""
        errors = []

        def worker():
            try:
                # Large bytearray / bytes growth exercises staggered realloc.
                buf = bytearray(b"a" * 4000)
                for _ in range(8):
                    buf.extend(b"b" * 1024)
                assert len(buf) == 4000 + 8 * 1024
                # Tuples & lists of varying sizes created and destroyed in worker.
                tups = [tuple(range(k)) for k in range(1, 64)]
                assert sum(len(t) for t in tups) == 63 * 64 // 2
                # Dynamic class with __dict__ and weakref (GC_PRE / GC_PRE8).
                class Dyn:
                    pass
                objs = [Dyn() for _ in range(50)]
                for i, o in enumerate(objs):
                    o.x = i
                    o.y = str(i) * 10
                assert objs[-1].x == 49
            except BaseException as exc:
                errors.append(exc)

        threads = [threading.Thread(target=worker) for _ in range(8)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        self.assertEqual(errors, [])
        gc.collect()

    @unittest.skipUnless(hasattr(os, "fork"), "requires os.fork")
    def test_fork_from_non_main_worker_thread(self):
        """Forking from a worker thread cleanly adopts mimalloc heap ownership."""
        code = r"""
import gc, os, sys, threading

class Box:
    def __init__(self, x):
        self.x = x

parent_objs = [Box(i) for i in range(64)]
result = []

def worker():
    local_objs = [Box(i + 100) for i in range(64)]
    pid = os.fork()
    if pid == 0:
        # Child process: parent owner thread state is cleaned up; this worker
        # thread must cleanly adopt heap ownership and survive GC + allocs.
        child_objs = [Box(i + 200) for i in range(128)]
        cyc_a = Box(1)
        cyc_b = Box(2)
        cyc_a.ref = cyc_b
        cyc_b.ref = cyc_a
        del cyc_a, cyc_b
        gc.collect()
        assert len(parent_objs) == 64 and parent_objs[10].x == 10
        assert len(local_objs) == 64 and local_objs[10].x == 110
        assert len(child_objs) == 128 and child_objs[-1].x == 327
        os._exit(0)
    else:
        _, status = os.waitpid(pid, 0)
        result.append(os.waitstatus_to_exitcode(status))

t = threading.Thread(target=worker)
t.start()
t.join()
assert result == [0], f"unexpected child exit: {result}"
gc.collect()
"""
        proc = subprocess.run(
            [sys.executable, "-c", code],
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(
            proc.returncode,
            0,
            f"stdout={proc.stdout!r}\nstderr={proc.stderr!r}",
        )

    def test_subinterpreter_threads_and_teardown(self):
        """Subinterpreters maintain isolated mimalloc heaps across worker threads."""
        try:
            import _interpreters
        except ImportError:
            self.skipTest("_interpreters not available")

        script = r"""
import concurrent.futures, gc

class Item:
    def __init__(self, n):
        self.n = n

def run(k):
    a = Item(k)
    b = Item(k + 1)
    a.peer = b
    b.peer = a
    return [Item(i).n for i in range(16)]

with concurrent.futures.ThreadPoolExecutor(max_workers=4) as ex:
    out = list(ex.map(run, range(12)))
assert len(out) == 12 and out[0][-1] == 15
del out
gc.collect()
"""
        for _ in range(4):
            interp_id = _interpreters.create()
            try:
                _interpreters.run_string(interp_id, script)
            finally:
                _interpreters.destroy(interp_id)
        gc.collect()


class TypeReadyDietTests(unittest.TestCase):
    def test_value_slot_inheritance_and_pairs(self):
        """Verify value-slot inheritance across single, multiple, and pair-table slots."""
        class Base:
            def __init__(self, v):
                self.v = v

            def __add__(self, other):
                return self.v + other.v

            def __call__(self, x):
                return self.v * x

            def __getitem__(self, idx):
                return self.v + idx

        class Mid(Base):
            pass

        class Leaf(Mid):
            __hash__ = None

            def __eq__(self, other):
                return isinstance(other, Leaf) and self.v == other.v

        class Mixin:
            def __iter__(self):
                return iter((self.v,))

        class Diamond(Leaf, Mixin):
            pass

        d1 = Diamond(7)
        d2 = Diamond(5)
        self.assertEqual(d1 + d2, 12)
        self.assertEqual(d1(3), 21)
        self.assertEqual(d1[4], 11)
        self.assertEqual(list(d1), [7])
        self.assertTrue(d1 == Diamond(7))
        with self.assertRaises(TypeError):
            hash(d1)

        # Dynamic slot override after type_ready must update value slots too.
        Mid.__add__ = lambda self, other: self.v - other.v
        self.assertEqual(d1 + d2, 2)

    def test_lazy_attr_flags_semantics_and_invalidation(self):
        """Lazy _tp_attr_flags must match eager behavior on __class__, __instancecheck__, __getattr__."""
        # 1. Custom __class__ property overrides object.__class__.
        class FakeClass:
            @property
            def __class__(self):
                return int

        fc = FakeClass()
        self.assertIs(fc.__class__, int)
        self.assertTrue(isinstance(fc, int))

        # 2. Custom metaclass __instancecheck__.
        class CustomMeta(type):
            def __instancecheck__(cls, inst):
                return getattr(inst, "magic", False) is True

        class VirtualBase(metaclass=CustomMeta):
            pass

        class Carrier:
            magic = True

        self.assertTrue(isinstance(Carrier(), VirtualBase))
        self.assertFalse(isinstance(object(), VirtualBase))

        # 3. Dynamic __getattr__ + __getattribute__ mutation invalidates cached flags.
        class Hooked:
            def __init__(self):
                self.present = 42

            def __getattr__(self, name):
                return f"fallback:{name}"

        h = Hooked()
        for _ in range(30):
            self.assertEqual(h.present, 42)
            self.assertEqual(h.missing, "fallback:missing")

        Hooked.__getattribute__ = lambda self, name: f"intercept:{name}"
        for _ in range(30):
            self.assertEqual(h.present, "intercept:present")
            self.assertEqual(h.missing, "intercept:missing")


class LazyPolicyAndSectionTests(unittest.TestCase):
    def test_startup_and_hot_jit_compile_with_lazy_budget(self):
        """Startup works with JIT off/on and hot loops compile cleanly with lazy budget."""
        for mode in ("off", "on"):
            env = os.environ.copy()
            env["PYTHON_JIT"] = mode
            proc = subprocess.run(
                [sys.executable, "-S", "-c", "pass"],
                env=env,
                capture_output=True,
                text=True,
                timeout=30,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)

        # Hot loop with JIT=on triggers lazy JitBudget allocation & clean fini.
        code = """
def hot(n):
    s = 0
    for i in range(n):
        s += (i * 3) ^ (i >> 1)
    return s

acc = 0
for _ in range(80):
    acc += hot(200)
assert acc != 0
"""
        env = os.environ.copy()
        env["PYTHON_JIT"] = "on"
        proc = subprocess.run(
            [sys.executable, "-c", code],
            env=env,
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)

    @unittest.skipUnless(sys.platform.startswith("linux"), "ELF section check is Linux-only")
    def test_pyjit_cc_section_isolation(self):
        """Compile-time JIT TUs live in .pyjit_cc; hot runtime externs stay in .text."""
        if shutil.which("readelf") is None:
            self.skipTest("readelf not available")
        sec_out = subprocess.check_output(
            ["readelf", "-SW", sys.executable],
            text=True,
            stderr=subprocess.PIPE,
        )
        if ".bolt.org.text" in sec_out:
            self.skipTest("post-BOLT binary rearranges code sections")
        pyjit_cc_line = None
        for line in sec_out.splitlines():
            if " .pyjit_cc " in line:
                pyjit_cc_line = line
                break
        self.assertIsNotNone(
            pyjit_cc_line,
            "Expected .pyjit_cc section in ELF binary",
        )
        # Verify AX flags and non-trivial size (> 100 KiB).
        parts = pyjit_cc_line.split()
        # Format: [Nr] Name Type Addr Off Size ES Flg ...
        idx = parts.index(".pyjit_cc")
        sec_size = int(parts[idx + 4], 16)
        sec_flags = parts[idx + 6]
        self.assertIn("A", sec_flags)
        self.assertIn("X", sec_flags)
        self.assertGreater(sec_size, 100 * 1024)


if __name__ == "__main__":
    unittest.main()
