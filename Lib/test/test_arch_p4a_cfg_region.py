"""Tests for Track P4A: Atomic MJCfgRewriter (mj_cfg_*) and explicit MJRegion
tracking for virtual iterators (MJ_REGION_VITER) and 2D buffer leases
(MJ_REGION_LEASE).
"""

import array
import unittest


class _ObjWithAttr:
    def __init__(self, scale, offset):
        self.scale = scale
        self.offset = offset


class _SlotsPair:
    __slots__ = ("x", "y")

    def __init__(self, x, y):
        self.x = x
        self.y = y


class _CustomCmp:
    def __init__(self, val):
        self.val = val

    def __lt__(self, other):
        return self.val < other.val

    def __eq__(self, other):
        if isinstance(other, _CustomCmp):
            return self.val == other.val
        return self.val == other


class TestP4ANestedVitersAndLicm(unittest.TestCase):
    """Nested virtualized enumerate/zip/slice loops with LICM preheaders,
    entry adapters, empty-jump threading, and materialization bailouts."""

    def test_nested_enum_zip_licm_bailout(self):
        def kernel(rows_a, rows_b, cfg, start_idx, stop_at):
            total = 0
            for i, pair in enumerate(zip(rows_a, rows_b), start_idx):
                row_a, row_b = pair
                s = 0
                for j, (x, y) in enumerate(zip(row_a, row_b)):
                    # Invariant attribute loads hoisted into LICM preheader.
                    v = (x * cfg.scale) + (y + cfg.offset)
                    if i == stop_at and j == 2:
                        # Trigger type/deopt bailout mid-nested-viter.
                        s += int(str(v))
                    else:
                        s += v
                total += i * s
            return total

        rows_a = [[k + r for k in range(8)] for r in range(6)]
        rows_b = [[k * 2 + r for k in range(8)] for r in range(6)]
        cfg = _ObjWithAttr(3, 5)

        expected = 0
        for i, (ra, rb) in enumerate(zip(rows_a, rows_b), 2):
            expected += i * sum(x * 3 + y + 5 for x, y in zip(ra, rb))

        # Warm up Method-JIT with pure hot runs.
        for _ in range(12):
            self.assertEqual(kernel(rows_a, rows_b, cfg, 2, -1), expected)

        # Trigger mid-loop bailout inside nested viter.
        self.assertEqual(kernel(rows_a, rows_b, cfg, 2, 4), expected)

        # Trigger LICM preheader guard failure (different cfg type) while
        # outer viter is active, forcing outer materialization.
        class _AltCfg:
            scale = 3
            offset = 5

        self.assertEqual(kernel(rows_a, rows_b, _AltCfg(), 2, -1), expected)

        # Trigger inner zip materialization with non-int element.
        mixed_b = [list(r) for r in rows_b]
        mixed_b[3][4] = 1.5
        expected_mixed = 0
        for i, (ra, rb) in enumerate(zip(rows_a, mixed_b), 2):
            expected_mixed += i * sum(x * 3 + y + 5 for x, y in zip(ra, rb))
        self.assertEqual(kernel(rows_a, mixed_b, cfg, 2, -1), expected_mixed)

    def test_triple_nested_viter_slice_and_empty_jump_threading(self):
        def kernel(seqs, flag):
            acc = 0
            for i, seq in enumerate(seqs):
                for a, b in zip(seq[:-1], seq[1:]):
                    # Empty-jump / continue chains inside nested viters.
                    if flag == 0:
                        pass
                    elif flag == 1:
                        if a < 0:
                            continue
                    else:
                        if b < 0:
                            break
                    for v in seq[1:5]:
                        if v == 999:
                            return -1
                        acc += i + a + b + v
            return acc

        seqs = [[1, 2, 3, 4, 5, 6] for _ in range(5)]
        ref = 0
        for i, seq in enumerate(seqs):
            for a, b in zip(seq[:-1], seq[1:]):
                for v in seq[1:5]:
                    ref += i + a + b + v

        for _ in range(12):
            self.assertEqual(kernel(seqs, 0), ref)
            self.assertEqual(kernel(seqs, 1), ref)
            self.assertEqual(kernel(seqs, 2), ref)

        seqs_break = [[1, 2, -3, 4, 5, 6] for _ in range(5)]
        ref_break = 0
        for i, seq in enumerate(seqs_break):
            for a, b in zip(seq[:-1], seq[1:]):
                if b < 0:
                    break
                for v in seq[1:5]:
                    ref_break += i + a + b + v
        self.assertEqual(kernel(seqs_break, 2), ref_break)

        seqs_ret = [[1, 2, 3, 999, 5, 6]]
        self.assertEqual(kernel(seqs_ret, 0), -1)

    def test_viter_with_entry_adapter_and_exception_exit(self):
        def kernel(xs, ys, limit, mode):
            acc = 0
            # Inner loop preceded by conditional branch so entry adapters
            # guard cross-block facts on loop headers.
            k = 1 if mode else 2
            for i, (x, y) in enumerate(zip(xs, ys)):
                inner = 0
                for j in range(limit):
                    if j == 3 and x < 0:
                        raise ValueError("neg")
                    inner += (x + y) * k + j
                acc += i + inner
            return acc

        xs = [1, 2, 3, 4, 5, 6]
        ys = [10, 20, 30, 40, 50, 60]
        ref = sum(
            i + sum((x + y) * 1 + j for j in range(6))
            for i, (x, y) in enumerate(zip(xs, ys))
        )
        for _ in range(12):
            self.assertEqual(kernel(xs, ys, 6, True), ref)

        with self.assertRaises(ValueError):
            kernel([1, 2, -5, 4], [10, 20, 30, 40], 6, True)


class TestP4ABufferLeases(unittest.TestCase):
    """2D buffer lease windows and LICM-hoisted loop leases, standalone and
    nested inside virtualized iterators, verifying zero leaked Py_buffer leases
    on normal exit, guard bailout, and exception paths."""

    def _make_2d_view(self, rows, cols):
        buf = bytearray(rows * cols)
        mv = memoryview(buf).cast("B", shape=(rows, cols))
        return buf, mv

    def test_buffer_lease_window_and_bailout_release(self):
        def fill_window(mv, row, c0, val0, val1, val2):
            mv[row, c0] = val0
            mv[row, c0 + 1] = val1
            mv[row, c0 + 2] = val2
            return row

        buf, mv = self._make_2d_view(8, 8)
        for _ in range(12):
            for r in range(8):
                self.assertEqual(fill_window(mv, r, 1, r + 1, r + 2, r + 3), r)

        # Trigger guard bailouts (out-of-range value, bad index) inside lease window.
        with self.assertRaises(ValueError):
            fill_window(mv, 0, 1, 1, 300, 3)
        with self.assertRaises(IndexError):
            fill_window(mv, 0, 6, 1, 2, 3)

        # Releasing memoryview and resizing bytearray proves no leaked Py_buffer lease.
        mv.release()
        buf.append(42)
        self.assertEqual(buf[-1], 42)

    def test_licm_hoisted_buffer_lease_inside_viter(self):
        def fill_matrix_enum(mv, weights, n_cols):
            total = 0
            for r, w in enumerate(weights):
                # Inner loop eligible for LICM-hoisted 2D buffer lease while
                # outer enumerate viter is live.
                for c in range(n_cols):
                    v = (r + c + w) & 0xFF
                    mv[r, c] = v
                    total += v
            return total

        rows, cols = 10, 12
        buf, mv = self._make_2d_view(rows, cols)
        weights = [i * 3 for i in range(rows)]
        expected = sum(
            (r + c + w) & 0xFF
            for r, w in enumerate(weights)
            for c in range(cols)
        )

        for _ in range(12):
            self.assertEqual(fill_matrix_enum(mv, weights, cols), expected)
        self.assertEqual(mv[3, 5], (3 + 5 + 9) & 0xFF)

        # Trigger out-of-bounds bailout inside LICM-hoisted lease + outer viter:
        # must release buffer lease AND materialize outer viter cleanly.
        with self.assertRaises(IndexError):
            fill_matrix_enum(mv, weights, cols + 2)

        # Trigger type mismatch bailout on mv after warming up.
        class _FakeGrid:
            def __init__(self):
                self.data = {}

            def __setitem__(self, key, val):
                self.data[key] = val

        fg = _FakeGrid()
        self.assertEqual(fill_matrix_enum(fg, weights, cols), expected)
        self.assertEqual(fg.data[(3, 5)], (3 + 5 + 9) & 0xFF)

        # Verify zero leaked Py_buffer leases on buf.
        mv.release()
        buf.append(99)
        self.assertEqual(buf[-1], 99)


class TestP4ASwitchAndPeaInViters(unittest.TestCase):
    """Switch formation, PEA scalarization, scalar compare lowering, mask
    fusion, and sink-copies inside virtualized iterator loops."""

    def test_switch_formation_inside_viter(self):
        def dispatch_in_viter(xs, ys):
            acc = 0
            for i, (k, v) in enumerate(zip(xs, ys)):
                if k == 0:
                    d = v + 1
                elif k == 1:
                    d = v * 2
                elif k == 2:
                    d = v - 3
                elif k == 3:
                    d = v + 7
                elif k == 4:
                    d = v * 3
                elif k == 5:
                    d = v + 11
                else:
                    d = v
                acc += i + d
            return acc

        xs = [0, 1, 2, 3, 4, 5, 6, 2, 4, 1] * 4
        ys = list(range(len(xs)))
        def ref(xs_, ys_):
            acc = 0
            for i, (k, v) in enumerate(zip(xs_, ys_)):
                if k == 0:
                    d = v + 1
                elif k == 1:
                    d = v * 2
                elif k == 2:
                    d = v - 3
                elif k == 3:
                    d = v + 7
                elif k == 4:
                    d = v * 3
                elif k == 5:
                    d = v + 11
                else:
                    d = v
                acc += i + d
            return acc

        expected = ref(xs, ys)
        for _ in range(12):
            self.assertEqual(dispatch_in_viter(xs, ys), expected)

        # Non-int key triggers switch cold fallback inside live viter.
        xs_fallback = [0, 1, "bad", 3, 4, 5, 6]
        ys_fallback = [10, 20, 30, 40, 50, 60, 70]
        self.assertEqual(
            dispatch_in_viter(xs_fallback, ys_fallback),
            ref(xs_fallback, ys_fallback),
        )

    def test_pea_and_scalar_compare_inside_viter(self):
        def kernel(xs, ys, thresh, escape_at):
            acc = 0.0
            escaped = None
            for i, (a, b) in enumerate(zip(xs, ys)):
                # Non-escaping tuple + slots instance + float/int scalar compare
                # inside a virtualized zip/enumerate loop.
                t = (a + 1, b + 2)
                p = _SlotsPair(t[0], t[1])
                if p.x < thresh:
                    acc += p.x + p.y
                else:
                    acc += p.y - p.x
                if i == escape_at:
                    escaped = (p.x, p.y)
            return acc, escaped

        xs = [float(i) for i in range(20)]
        ys = [float(i * 2) for i in range(20)]

        def ref(xs_, ys_, thresh_, escape_at_):
            acc = 0.0
            escaped = None
            for i, (a, b) in enumerate(zip(xs_, ys_)):
                px, py = a + 1, b + 2
                if px < thresh_:
                    acc += px + py
                else:
                    acc += py - px
                if i == escape_at_:
                    escaped = (px, py)
            return acc, escaped

        exp_hot = ref(xs, ys, 10.5, -1)
        for _ in range(12):
            self.assertEqual(kernel(xs, ys, 10.5, -1), exp_hot)

        # Trigger cold escape materialization inside viter.
        self.assertEqual(kernel(xs, ys, 10.5, 13), ref(xs, ys, 10.5, 13))

        # Trigger scalar-compare slow-path guard bailout inside viter using
        # custom comparable objects.
        def cmp_in_viter(items, limit):
            cnt = 0
            for i, x in enumerate(items):
                if x < limit:
                    cnt += i + 1
            return cnt

        f_items = [float(i) for i in range(16)]
        for _ in range(12):
            self.assertEqual(cmp_in_viter(f_items, 8.5), sum(range(1, 10)))

        c_items = [_CustomCmp(i) for i in range(16)]
        self.assertEqual(
            cmp_in_viter(c_items, _CustomCmp(8.5)),
            sum(range(1, 10)),
        )

    def test_mask_fusion_and_inline_retire_inside_viter(self):
        def kernel(xs, mod_mul, early_stop):
            acc = 0
            for i, x in enumerate(xs):
                h = (x * mod_mul) & 0xFFFF
                acc = (acc + h + i) & 0xFFFFFF
                if i == early_stop:
                    return acc
            return acc

        xs = [i * 17 + 3 for i in range(30)]
        ref = 0
        for i, x in enumerate(xs):
            ref = (ref + ((x * 2654435761) & 0xFFFF) + i) & 0xFFFFFF

        for _ in range(12):
            self.assertEqual(kernel(xs, 2654435761, -1), ref)

        ref_early = 0
        for i, x in enumerate(xs):
            ref_early = (ref_early + ((x * 2654435761) & 0xFFFF) + i) & 0xFFFFFF
            if i == 11:
                break
        self.assertEqual(kernel(xs, 2654435761, 11), ref_early)


if __name__ == "__main__":
    unittest.main()
