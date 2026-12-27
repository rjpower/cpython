"""Regression tests for Iter 107 Track 107A (Round-51 Modules/** + AArch64 fixes).

Covers:
1. R51-O06 (Modules/_opcode.c): _opcode.get_ir_contract() on a module created
   via importlib.util.module_from_spec() before Py_mod_exec (when module state
   is NULL or ir_contract_type is NULL) does not SIGSEGV, returns valid
   IRContract entries, and cleans up cleanly without leaking.
2. R51-O04 (Modules/arraymodule.c): array._array_reconstructor() parses
   typecode and mformat_code before validating arraytype in the impl body,
   matching upstream exception precedence (e.g. OverflowError on huge
   mformat_code) and exact TypeError wording ("first argument must be a type
   object, not ...").
3. Static AArch64 (Python/jit/backends/aarch64/method.c): emit_tramp_raise()
   and mj_get_shared_exits() raise_tail load eval_activation into A64_X9
   instead of clobbering TAIL_ARG(0) (A64_X0 under non-preserve_none builds),
   and OSR trace entry tail jump saves A64_X2 to A64_X9 before setting
   TAIL_ARG(2).
"""

import array
import gc
import importlib.util
import os
import re
import unittest

import _opcode


class OpcodeUninitializedModuleTests(unittest.TestCase):
    """R51-O06: _opcode module created via module_from_spec before exec_module."""

    def test_get_ir_contract_before_exec_module(self):
        spec = importlib.util.find_spec("_opcode")
        self.assertIsNotNone(spec)
        mod = importlib.util.module_from_spec(spec)
        self.assertTrue(hasattr(mod, "get_ir_contract"))

        contract = mod.get_ir_contract()
        expected = _opcode.get_ir_contract()
        self.assertIsInstance(contract, tuple)
        self.assertEqual(len(contract), len(expected))
        for got, exp in zip(contract, expected):
            if exp is None:
                self.assertIsNone(got)
            else:
                self.assertIsNotNone(got)
                self.assertEqual(tuple(got), tuple(exp))
                self.assertEqual(got.flags, exp.flags)
                self.assertEqual(got.effects, exp.effects)
                self.assertEqual(got.roles, exp.roles)
                self.assertEqual(got.operands, exp.operands)

    def test_get_ir_contract_repeated_and_gc_before_exec(self):
        spec = importlib.util.find_spec("_opcode")
        for _ in range(5):
            mod = importlib.util.module_from_spec(spec)
            c1 = mod.get_ir_contract()
            c2 = mod.get_ir_contract()
            self.assertEqual(len(c1), _opcode.IR_NUM_HANDLERS)
            self.assertEqual(len(c2), _opcode.IR_NUM_HANDLERS)
            del c1, c2, mod
        gc.collect()

    def test_get_ir_contract_before_and_after_exec_module(self):
        spec = importlib.util.find_spec("_opcode")
        mod = importlib.util.module_from_spec(spec)
        before = mod.get_ir_contract()
        spec.loader.exec_module(mod)
        after = mod.get_ir_contract()
        self.assertEqual(len(before), len(after))
        non_none = [row for row in after if row is not None]
        self.assertTrue(non_none)
        for row in non_none:
            self.assertIsInstance(row, mod.IRContract)

        # Re-executing the module must not leak or corrupt ir_contract_type.
        spec.loader.exec_module(mod)
        after2 = mod.get_ir_contract()
        self.assertEqual(len(after2), len(after))
        for row in after2:
            if row is not None:
                self.assertIsInstance(row, mod.IRContract)

    def test_other_opcode_functions_before_exec_module(self):
        spec = importlib.util.find_spec("_opcode")
        mod = importlib.util.module_from_spec(spec)

        self.assertIsInstance(mod.is_valid(0), bool)
        self.assertIsInstance(mod.has_arg(0), bool)
        self.assertIsInstance(mod.has_const(0), bool)
        self.assertIsInstance(mod.has_name(0), bool)
        self.assertIsInstance(mod.has_jump(0), bool)
        self.assertIsInstance(mod.has_free(0), bool)
        self.assertIsInstance(mod.has_local(0), bool)
        self.assertIsInstance(mod.has_exc(0), bool)
        self.assertIsInstance(mod.get_nb_ops(), list)
        self.assertIsInstance(mod.get_intrinsic1_descs(), list)
        self.assertIsInstance(mod.get_intrinsic2_descs(), list)
        self.assertIsInstance(mod.get_special_method_names(), list)
        self.assertEqual(len(mod.get_ir_handler_names()), _opcode.IR_NUM_HANDLERS)

        def sample():
            return 1 + 2

        sample()
        self.assertIsInstance(mod.get_exception_entries(sample.__code__), list)
        self.assertIsInstance(mod.get_recovery_entries(sample.__code__), tuple)


class ArrayReconstructorParityTests(unittest.TestCase):
    """R51-O04: array._array_reconstructor argument parsing & error parity."""

    def test_r51_o04_exact_cases(self):
        recon = array._array_reconstructor
        with self.assertRaisesRegex(
            TypeError, r"^first argument must be a type object, not int$"
        ):
            recon(1, "b", 0, b"")

        with self.assertRaisesRegex(
            TypeError, r"^first argument must be a type object, not int$"
        ):
            recon(1, "bad", 0, b"")

        with self.assertRaisesRegex(
            OverflowError, r"^Python int too large to convert to C int$"
        ):
            recon(1, "b", 1 << 100, b"")

    def test_non_type_first_arg_inline_and_boxed_values(self):
        recon = array._array_reconstructor
        samples = [
            (0, "int"),
            (-42, "int"),
            (1 << 100, "int"),
            (1.5, "float"),
            (True, "bool"),
            (None, "NoneType"),
            ("not_a_type", "str"),
            ([1, 2], "list"),
        ]
        for bad_type, expected_name in samples:
            with self.subTest(bad_type=bad_type):
                with self.assertRaisesRegex(
                    TypeError,
                    rf"^first argument must be a type object, not {re.escape(expected_name)}$",
                ):
                    recon(bad_type, "b", 0, b"")

    def test_clinic_argument_precedence_matches_upstream(self):
        recon = array._array_reconstructor
        # Argument 2 (typecode: str) is validated in Clinic before arraytype in impl.
        with self.assertRaises(TypeError) as cm:
            recon(1, 123, 0, b"")
        self.assertIn("argument 2", str(cm.exception))
        self.assertIn("str", str(cm.exception))

        # Argument 3 (mformat_code: int) is converted in Clinic before arraytype in impl.
        with self.assertRaises(TypeError) as cm:
            recon(1, "b", "not_int", b"")
        self.assertIn("int", str(cm.exception))

        # Non-subclass type -> impl subtype check.
        with self.assertRaisesRegex(
            TypeError, r"^int is not a subtype of array\.array$"
        ):
            recon(int, "b", 0, b"")

        # Valid type, invalid typecode / mformat_code / items.
        with self.assertRaisesRegex(
            ValueError, r"^second argument must be a valid type code$"
        ):
            recon(array.array, "bad", 0, b"")

        with self.assertRaisesRegex(
            ValueError, r"^third argument must be a valid machine format code\.$"
        ):
            recon(array.array, "b", 999, b"")

        with self.assertRaisesRegex(
            TypeError, r"^fourth argument should be bytes, not int$"
        ):
            recon(array.array, "b", 0, 123)

    def test_valid_reconstruction_and_hot_loop(self):
        recon = array._array_reconstructor

        class MyArray(array.array):
            pass

        def run_valid(cls):
            out = None
            for _ in range(200):
                # mformat_code 0 = UNSIGNED_INT8, 1 = SIGNED_INT8, 2 = UNSIGNED_INT16_LE
                a = recon(cls, "b", 1, b"\x01\x02\x7f")
                self.assertIs(type(a), cls)
                self.assertEqual(list(a), [1, 2, 127])
                b = recon(cls, "H", 2, b"\x01\x00\x02\x00")
                self.assertIs(type(b), cls)
                self.assertEqual(list(b), [1, 2])
                out = (a, b)
            return out

        run_valid(array.array)
        run_valid(MyArray)

        def run_errors():
            n_type = 0
            n_ovf = 0
            for _ in range(150):
                try:
                    recon(1, "b", 0, b"")
                except TypeError as e:
                    if str(e) == "first argument must be a type object, not int":
                        n_type += 1
                try:
                    recon(1, "b", 1 << 100, b"")
                except OverflowError:
                    n_ovf += 1
            return n_type, n_ovf

        self.assertEqual(run_errors(), (150, 150))


class AArch64StaticRaiseTrampolineAuditTests(unittest.TestCase):
    """Static verification that AArch64 raise/OSR trampolines do not clobber TAIL_ARG."""

    def test_aarch64_method_no_tail_arg_clobber(self):
        repo_root = os.path.dirname(os.path.dirname(os.path.dirname(__file__)))
        a64_method = os.path.join(
            repo_root, "Python", "jit", "backends", "aarch64", "method.c"
        )
        if not os.path.exists(a64_method):
            self.skipTest("source tree not available")
        with open(a64_method, "r", encoding="utf-8") as f:
            src = f.read()

        # Must never load eval_activation into A64_X0 (aliases TAIL_ARG(0) on
        # non-preserve_none AArch64 builds).
        self.assertNotRegex(
            src,
            r"a64_load\([^;]*A64_X0\s*,\s*TAIL_ARG\(0\)\s*,\s*\(int32_t\)offsetof\(_PyThreadStateImpl,\s*eval_activation\)",
        )
        # Both raise_tail (mj_get_shared_exits) and emit_tramp_raise must load
        # eval_activation into A64_X9.
        matches = re.findall(
            r"a64_load\([^;]*A64_X9\s*,\s*TAIL_ARG\(0\)\s*,\s*\(int32_t\)offsetof\(_PyThreadStateImpl,\s*eval_activation\)",
            src,
        )
        self.assertEqual(len(matches), 2)

        # Must never branch via a64_br(&c->a, A64_X2) right after clobbering
        # TAIL_ARG(2) (aliases A64_X2 on non-preserve_none builds).
        self.assertNotRegex(
            src,
            r"TAIL_ARG\(2\)[^;]*;[^;]*TAIL_ARG\(3\)[^;]*;\s*emit_mj_epilogue\([^;]*;\s*a64_br\(&c->a,\s*A64_X2\)",
        )


if __name__ == "__main__":
    unittest.main()
