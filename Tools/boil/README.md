# Tools/boil

Two tools for the runtime's private ABI and reference ownership.

- `traverse_audit.py` finds object types that hold references that no
  `tp_traverse` visits, the holes that the tracing verifier
  (`-X gcverify`, `Python/gc_verify.c`) reports. Run
  `python Tools/boil/traverse_audit.py` from the repository root. It prints
  three lists: types with references and no traverse, types that probably
  inherit one, and types whose traverse misses a member that `tp_dealloc` or
  `tp_clear` releases. `--missing-only` prints the first two. It always exits
  0; it has no allow list.
- `patch_private_abi_wheels.py` reproduces the bundled pip and setuptools
  wheels (`Lib/ensurepip/_bundled`, `Lib/test/wheeldata`) from their
  upstream originals. `test_patch_private_abi_wheels.py` tests it, and
  [private_abi_packaging.md](private_abi_packaging.md) gives the commands and
  a known gap.
