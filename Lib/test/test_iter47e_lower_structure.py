import array
import collections
import re
import subprocess
import sys
import unittest


def _run_method_dump(code_snippet, dump_level="ir"):
    env = dict(
        PYTHON_JIT="on",
        PYTHON_TRACE="off",
    )
    proc = subprocess.run(
        [sys.executable, "-X", f"method_dump={dump_level}", "-c", code_snippet],
        capture_output=True,
        text=True,
        env=env,
        timeout=60,
    )
    if proc.returncode != 0:
        raise AssertionError(
            f"subprocess failed ({proc.returncode}):\n{proc.stderr}\n{proc.stdout}"
        )
    return proc.stdout + "\n" + proc.stderr


class LowerStructureHotProbe1Test(unittest.TestCase):
    def test_in_loop_u8_dict_probe1_stays_hot(self):
        # Monomorphic u8 dict (<= 85 entries -> dk_log2_size <= 7) inside a hot
        # loop must keep its probe-1 collision block in .hot rather than .cold,
        # while an identical out-of-loop dict lookup keeps probe-1 cold.
        code = """
def u8_loop_lookup(d, ks):
    total = 0
    for k in ks:
        total += d[k]
    return total

def u8_out_of_loop_lookup(d, k):
    return d[k]

d = {f"k{i:02d}": i for i in range(40)}
ks = list(d.keys())
for _ in range(500):
    assert u8_loop_lookup(d, ks) == sum(range(40))
for _ in range(15000):
    assert u8_out_of_loop_lookup(d, "k05") == 5
"""
        log = _run_method_dump(code, dump_level="summary")
        self.assertIn("u8_loop_lookup", log)
        self.assertIn("u8_out_of_loop_lookup", log)

        # Parse blocks=TOTAL(HOT/COLD) from the final (tier=2) compilation of each.
        def _last_hot_cold(name):
            matches = re.findall(
                rf"\[method-jit\] {name}\b.*blocks=\d+\((\d+)/(\d+)\)",
                log,
            )
            self.assertTrue(matches, f"Missing {name} summary in:\n{log}")
            return int(matches[-1][0]), int(matches[-1][1])

        loop_hot, loop_cold = _last_hot_cold("u8_loop_lookup")
        flat_hot, flat_cold = _last_hot_cold("u8_out_of_loop_lookup")
        # In-loop u8 dict lookup keeps probe1 in .hot, yielding strictly more
        # hot blocks than the identical out-of-loop u8 dict lookup.
        self.assertGreater(loop_hot, flat_hot, log)
        self.assertGreaterEqual(loop_hot, 12, log)

    def test_u8_and_u16_dict_probe1_heavy_collisions_correctness(self):
        # Construct u8 (30 keys, table size 64) and u16 (400 keys, table size 1024)
        # dicts with colliding int keys (k, k + table_size, k + 2*table_size)
        # and distinct non-interned compact-ASCII strings so probe-1 runs heavily.
        def sum_lookup(d, keys):
            acc = 0
            for k in keys:
                acc += d[k]
            return acc

        # u8 int dict with deliberate stride-64 collisions
        u8_int = {}
        u8_keys = []
        for base in range(10):
            for step in range(3):
                k = base + step * 64
                u8_int[k] = k * 3 + 1
                u8_keys.append(k)
        expected_u8 = sum(u8_int[k] for k in u8_keys)
        for _ in range(80):
            self.assertEqual(sum_lookup(u8_int, u8_keys), expected_u8)

        # u16 int dict with deliberate stride-1024 collisions
        u16_int = {}
        u16_keys = []
        for base in range(120):
            for step in range(3):
                k = base + step * 1024
                u16_int[k] = k + 7
                u16_keys.append(k)
        expected_u16 = sum(u16_int[k] for k in u16_keys)
        for _ in range(50):
            self.assertEqual(sum_lookup(u16_int, u16_keys), expected_u16)

        # Non-interned compact ASCII strings in u8 dict
        u8_str = {f"key_{i:02d}": i for i in range(42)}
        fresh_keys = ["".join(["key_", f"{i:02d}"]) for i in range(42)]
        for _ in range(80):
            self.assertEqual(sum_lookup(u8_str, fresh_keys), sum(range(42)))


class DeclarativeDispatchPrecedenceTest(unittest.TestCase):
    def test_dict_before_buffer_subscript_precedence(self):
        # operations.def places dict subscript strictly before buffer getitem
        # for _PyJIT_OP_obj_Subscript.  Exercise dict-first->buffer and
        # buffer-first->dict transitions cleanly.
        def get_item(container, idx):
            return container[idx]

        def get_item_buf_first(container, idx):
            return container[idx]

        d = {0: 100, 1: 200, 2: 300, "x": 400}
        arr = array.array("q", [10, 20, 30, 40])
        mv = memoryview(arr)

        for _ in range(80):
            self.assertEqual(get_item(d, 1), 200)
            self.assertEqual(get_item(d, "x"), 400)
        # Polymorphic transition to typed buffer on a dict-warmed site
        for i in range(4):
            self.assertEqual(get_item(mv, i), (i + 1) * 10)

        for _ in range(80):
            self.assertEqual(get_item_buf_first(mv, 2), 30)
        # Polymorphic transition to dict on a buffer-warmed site
        self.assertEqual(get_item_buf_first(d, 0), 100)
        self.assertEqual(get_item_buf_first(d, "x"), 400)
        mv.release()

    def test_buffer_1d_2d_and_lease_window_release(self):
        def sum_1d_and_update(buf):
            n = len(buf)
            total = 0
            for i in range(n):
                v = buf[i]
                total += v
                buf[i] = v + 1
            return total

        def sum_2d_and_update(mv2d, rows, cols, fail_at=-1):
            total = 0
            for r in range(rows):
                for c in range(cols):
                    if fail_at == r * cols + c:
                        raise ValueError("early exit from lease window")
                    v = mv2d[r, c]
                    total += v
                    mv2d[r, c] = v + 2
            return total

        a1 = array.array("q", range(16))
        mv1 = memoryview(a1)
        for _ in range(60):
            before = sum(a1)
            self.assertEqual(sum_1d_and_update(mv1), before)
        mv1.release()

        a2 = array.array("q", range(12))
        mv2 = memoryview(a2).cast("B").cast("q", shape=(3, 4))
        for _ in range(60):
            before = sum(a2)
            self.assertEqual(sum_2d_and_update(mv2, 3, 4), before)
        with self.assertRaises(ValueError):
            sum_2d_and_update(mv2, 3, 4, fail_at=5)
        # Releasing mv2 must succeed (proving lease window released Py_buffer on throw).
        mv2.release()
        a2.append(99)
        self.assertEqual(a2[-1], 99)

    def test_generators_shared_yield_and_send(self):
        events = []

        class Tracked:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                events.append(self.tag)

        def multi_yield_gen(n):
            a = n + 1
            x = yield a
            b = a + (x if x is not None else 10)
            y = yield b
            c = b + (y if y is not None else 20)
            z = yield c
            return c + (z if z is not None else 30)

        def delegating_gen(n):
            res = yield from multi_yield_gen(n)
            yield res
            return res * 2

        def consume_for_iter(n):
            total = 0
            for v in delegating_gen(n):
                total += v
            return total

        for _ in range(80):
            self.assertEqual(consume_for_iter(5), 6 + 16 + 36 + 66)

        # Exercise Send.Gen and generator return value across hot iterations.
        def drive_send(n):
            g = multi_yield_gen(n)
            v1 = next(g)
            v2 = g.send(2)
            v3 = g.send(3)
            try:
                g.send(4)
            except StopIteration as exc:
                return (v1, v2, v3, exc.value)
            raise AssertionError("expected StopIteration")

        for _ in range(80):
            self.assertEqual(drive_send(10), (11, 13, 16, 20))

        # Generator close / return slot cleanup with __del__.
        def gen_with_local():
            t = Tracked("done")
            yield t.tag
            return 7

        events.clear()
        for _ in range(40):
            g = gen_with_local()
            self.assertEqual(next(g), "done")
            with self.assertRaises(StopIteration) as cm:
                next(g)
            self.assertEqual(cm.exception.value, 7)
        self.assertEqual(len(events), 40)

    def test_virtual_iterators_and_runtime_materialization(self):
        def sum_enum_zip_slice(xs, ys, break_at):
            total = 0
            for i, x in enumerate(xs, start=3):
                total += i * x
                if i == break_at:
                    break
            for a, b in zip(xs, ys):
                total += a + b
            for p, q in zip(xs[:-1], xs[1:]):
                total += q - p
            for v in xs[1:-1]:
                total += v
            return total

        xs = list(range(1, 20))
        ys = [x * 2 for x in xs]
        expected_full = sum_enum_zip_slice(xs, ys, -1)
        expected_break = sum_enum_zip_slice(xs, ys, 7)
        for _ in range(80):
            self.assertEqual(sum_enum_zip_slice(xs, ys, -1), expected_full)
            self.assertEqual(sum_enum_zip_slice(xs, ys, 7), expected_break)

        # Trigger cold exception exit inside virtual iterator regions to exercise
        # runtime/viter.c materialization helpers.
        def raise_in_viter(seq1, seq2):
            acc = 0
            for i, (a, b) in enumerate(zip(seq1, seq2)):
                acc += i + a + b
                if i == 4:
                    raise RuntimeError("viter cold exit")
            return acc

        for _ in range(40):
            with self.assertRaises(RuntimeError):
                raise_in_viter(xs, ys)

    def test_unpack_and_runtime_compact_unpack(self):
        def unpack_many(seq_a, seq_b):
            a0, a1, a2, a3 = seq_a
            b0, b1, b2, b3 = seq_b
            return a0 + a1 + a2 + a3 + b0 + b1 + b2 + b3

        t = (1, 2, 3, 4)
        l = [5, 6, 7, 8]
        for _ in range(80):
            self.assertEqual(unpack_many(t, l), 36)
            self.assertEqual(unpack_many(l, t), 36)
            self.assertEqual(unpack_many((x for x in range(4)), range(4, 8)), 28)

    def test_baseline_and_opt_tier_ops_and_target_compares(self):
        # Exercises deque truth (lower/numeric.c), attr/super/init (lower/attr.c,
        # lower/calls.c), intrinsics (lower/intrinsics.c), alloc/concat (lower/alloc.c),
        # and integer compare/branch fusion (target/lower_plan.c).
        class Base:
            def __init__(self, x):
                self.x = x

            def bump(self, d):
                return self.x + d

        class Child(Base):
            def __init__(self, x, y):
                super().__init__(x)
                self.y = y

            def bump(self, d):
                return super().bump(d) + self.y

        def kernel(n):
            dq = collections.deque()
            acc = 0
            for i in range(n):
                dq.append(i)
                if dq:
                    c = Child(i, i + 1)
                    if isinstance(c, Base) and i < n - 1:
                        acc += c.bump(2)
                    elif i <= n and i != 0:
                        acc += len(dq)
                    s = "ab" + str(i % 10)
                    if s == "ab5":
                        acc += 100
                    acc += dq.popleft()
            return acc

        ref = kernel(20)
        for _ in range(80):
            self.assertEqual(kernel(20), ref)


if __name__ == "__main__":
    unittest.main()
