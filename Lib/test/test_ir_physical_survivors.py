"""Physical EH survivors are independent of payload positions and drop order."""

import gc
import marshal
import struct
import types
import unittest
import weakref

from test.support.ir_semantics import semantic_parts, semantic_table


class SurvivorCodecTests(unittest.TestCase):
    def test_sparse_sets_round_trip_with_recovery_ids(self):
        records = [(1, 2, 0, 3, 8, 0, 1), (2, 3, 1, -1, 0, 0, 0)]
        sets = ((), (4, 7))
        data = semantic_table(b"\x81\x01\x03\x10\x01", records, sets)
        self.assertEqual(semantic_parts(data),
                         (b"\x81\x01\x03\x10\x01", records, sets))
        self.assertEqual(struct.unpack_from("<5I", data, 4), (2, 5, 2, 2, 2))

    def test_empty_map_and_position_independence(self):
        self.assertEqual(semantic_table(), b"")
        self.assertEqual(semantic_parts(b""), (b"", [], ((),)))
        row = (1, 2, 0, -1, 0, 0, 0)
        data = semantic_table(records=[row])
        self.assertEqual(semantic_parts(data), (b"", [row], ((),)))
        self.assertEqual(len(data), 24 + 28 + 8)


class PhysicalSurvivorRuntimeTests(unittest.TestCase):
    @staticmethod
    def image(keep=(7,)):
        from test.test_ir_completion import exception_entry
        from test.test_ir_transfer_admission import encoded
        # A real entry RESUME makes this public frame visible to the cleanup
        # callback; otherwise frame walking skips it as incomplete.
        words = [("RESUME", 0), ("LOAD_FAST_AND_CLEAR", 7, 0),
                 ("LOAD_FAST_AND_CLEAR", 4, 1),
                 ("LOAD_FAST_AND_CLEAR", 3, 2),
                 ("UNARY_NEGATIVE", 3, 3), ("RETURN_VALUE", 7),
                 ("POP_TOP", 9), ("RETURN_VALUE", 7)]
        return (lambda: None).__code__.replace(
            co_code=encoded(words), co_argcount=3, co_nlocals=3,
            co_varnames=("kept", "dropped", "raiser"), co_stacksize=7,
            co_linetable=b"", co_fbinit=b"", co_consts=(None,),
            co_exceptiontable=exception_entry(4, 1, 6, 9 << 1, keep=keep))

    def test_lower_drop_keeps_higher_owner_rooted_during_gc(self):
        import sys
        import _testinternalcapi
        refs, events = [], []
        code = self.image()

        class Kept:
            def __init__(self):
                refs.append(weakref.ref(self))

        class Dropped:
            def __del__(self):
                gc.collect()
                frame = sys._getframe(1)
                selected = _testinternalcapi.get_frame_selected_object_ids(frame)
                events.append((frame.f_code is code, id(refs[0]()) in selected))

        class Raiser:
            def __neg__(self):
                raise ValueError("physical cleanup")

        function = types.FunctionType(code, {})
        result = function(Kept(), Dropped(), Raiser())
        self.assertIs(result, refs[0]())
        self.assertEqual(events, [(True, True)])
        del result
        self.assertIsNone(refs[0]())

    def test_public_and_marshal_paths_preserve_sparse_set(self):
        from test.test_ir_call_roles import routes
        code = self.image()
        for admitted in routes(code):
            self.assertEqual(semantic_parts(admitted.co_exceptiontable)[2], ((), (7,)))
        self.assertEqual(marshal.loads(marshal.dumps(code)).co_exceptiontable,
                         code.co_exceptiontable)

    def test_malformed_sets_and_payload_overlap_are_rejected(self):
        from test.test_ir_admission import construct
        code = self.image()
        exceptions, records, _ = semantic_parts(code.co_exceptiontable)
        bad_sets = (((), (7, 7)), ((), (7, 4)), ((), (10,)),
                    ((7,), (4,)), ((), ()), ((), (9,)))
        maps = [semantic_table(exceptions, records, sets) for sets in bad_sets]
        invalid_id = bytearray(code.co_exceptiontable)
        invalid_id[24 + len(exceptions) - 1] = 2
        maps.append(bytes(invalid_id))
        truncated_pool = bytearray(code.co_exceptiontable)
        struct.pack_into("<I", truncated_pool, 20, 2)
        maps.append(bytes(truncated_pool))
        for data in maps:
            for route in (construct, lambda co, **kw: co.replace(**kw)):
                with self.subTest(data=data, route=route):
                    with self.assertRaisesRegex(ValueError, "survivor|semantic recovery"):
                        route(code, co_exceptiontable=data)

    def test_scalar_holes_preserve_calls_and_handled_exceptions(self):
        # Folded local reads, temporary projections and an outgoing call window
        # exercise allocation without assuming a particular adaptive handler.
        class Value:
            def __init__(self, number):
                self.number = number

        def target(left, right, use):
            try:
                return use(left.number + right.number, left.number * 2)
            except ArithmeticError:
                return right.number

        for _ in range(50):
            self.assertEqual(target(Value(3), Value(7), lambda a, b: (a, b)), (10, 6))
        def fail(*args):
            raise ArithmeticError
        self.assertEqual(target(Value(3), Value(7), fail), 7)


if __name__ == "__main__":
    unittest.main()
