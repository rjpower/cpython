"""Exception transfer IDs describe explicit protocol and retained homes."""

import dis
import marshal
import unittest

import _opcode
import _testinternalcapi

from test.support.ir_semantics import semantic_parts, semantic_table
from test.test_ir_admission import construct


class ExceptionTransferTests(unittest.TestCase):
    def template(self):
        def target(call):
            try:
                return call()
            except LookupError:
                return None
        return target.__code__

    def test_inspection_resolves_shared_transfer_ids(self):
        code = self.template()
        transfers = _opcode.get_exception_transfers(code)
        entries = _opcode.get_exception_entries(code)
        displayed = dis.Bytecode(code).exception_entries
        self.assertTrue(entries)
        self.assertEqual(len(entries), len(displayed))
        for (start, end, transfer), entry in zip(entries, displayed):
            target, exception, lasti, retained = transfers[transfer]
            self.assertEqual((entry.start, entry.end, entry.target),
                             (start, end, target))
            self.assertEqual((entry.exception, entry.lasti, entry.retained),
                             (exception, lasti, retained))
        self.assertTrue(all(row[3] == -1 or row[3] < len(transfers)
                            for row in _opcode.get_recovery_entries(code)))

    def test_malformed_descriptors_are_rejected_on_every_route(self):
        code = self.template()
        exceptions, records, transfers, ranges = semantic_parts(code.co_exceptiontable)
        target, first, count, exception, lasti = transfers[0]
        nwords = len(code.co_code) // 8
        nl = len(_testinternalcapi.get_co_localskinds(code))
        bad_descriptors = [
            (nwords, first, count, exception, lasti),
            (target, len(ranges) + 1, count, exception, lasti),
            (target, first, len(ranges) + 1, exception, lasti),
            (target, first, count, nl - 1, lasti),
            (target, first, count, exception, exception),
        ]
        for descriptor in bad_descriptors:
            changed = semantic_table(exceptions, records,
                                     [descriptor, *transfers[1:]], ranges)
            for route in (construct, lambda co, **kw: co.replace(**kw)):
                with self.subTest(descriptor=descriptor, route=route):
                    with self.assertRaisesRegex(ValueError, "semantic recovery"):
                        route(code, co_exceptiontable=changed, co_linetable=b"")
            self.assertEqual(len(changed), len(code.co_exceptiontable))
            payload = marshal.dumps(code)
            self.assertEqual(payload.count(code.co_exceptiontable), 1)
            with self.assertRaisesRegex(ValueError, "semantic recovery"):
                marshal.loads(payload.replace(code.co_exceptiontable, changed, 1))

    def test_retained_ranges_must_be_coalesced_and_protocol_disjoint(self):
        code = self.template()
        exceptions, records, transfers, ranges = semantic_parts(code.co_exceptiontable)
        target = transfers[0][0]
        nl = len(_testinternalcapi.get_co_localskinds(code))
        # Keep the protocol homes distinct and in bounds so the first case
        # tests canonical coalescing rather than a protocol overlap.
        for retained in ([(0, 1, 0, 0), (1, 2, 0, 0)],
                         [(0, 2, 0, 0), (1, 3, 0, 0)],
                         [(4, 5, 0, 0)], [(0, 1, 1, 0)], [(0, 1, 0, 1)]):
            descriptor = (target, len(ranges), len(retained), nl + 4, nl + 5)
            changed = semantic_table(exceptions, records,
                                     [descriptor, *transfers[1:]], ranges + retained)
            for route in (construct, lambda co, **kw: co.replace(**kw)):
                with self.subTest(retained=retained, route=route):
                    with self.assertRaisesRegex(ValueError, "semantic recovery"):
                        route(code, co_exceptiontable=changed, co_linetable=b"",
                              co_stacksize=max(code.co_stacksize, 6))


if __name__ == "__main__":
    unittest.main()
