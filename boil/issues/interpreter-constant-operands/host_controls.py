"""In-memory faults prove the new structural controls reject their defects."""

import io
import json
import unittest
from unittest.mock import patch

import host_tests


def main():
    cases = host_tests.load_module()
    generator = cases.ir_generator
    metadata = cases.ir_metadata_generator
    py_metadata = cases.py_metadata_generator
    address = generator.IRStack.address
    emit_metadata = metadata.generate_ir_metadata
    families = py_metadata.specialization_families

    def slot_rhs(stack, offset):
        if stack.layout.small_rhs and offset.as_int() == -1:
            return "IR_SLOT(IR_FIELD_C(this_instr))"
        return address(stack, offset)

    def wrong_fallback_form(filenames, analysis, domain, outfile):
        out = io.StringIO()
        emit_metadata(filenames, analysis, domain, out)
        outfile.write(out.getvalue().replace("[1][", "[0]["))

    def missing_specializations(analysis, domain):
        result = families(analysis, domain)
        return {base: [name for name in members if domain.sources[name] == name]
                for base, members in result.items()}

    controls = (
        ("read_immediate_as_slot", patch.object(generator.IRStack, "address", slot_rhs),
         "test_small_rhs_reuses_every_existing_body"),
        ("fallback_wrong_operand_form", patch.object(metadata, "generate_ir_metadata", wrong_fallback_form),
         "test_small_rhs_projection_and_generic_metadata"),
        ("profiler_missing_specializations", patch.object(py_metadata, "specialization_families", missing_specializations),
         "test_small_rhs_python_specialization_readers"),
    )
    receipts = []
    for name, mutation, test in controls:
        log = io.StringIO()
        with mutation:
            result = unittest.TextTestRunner(stream=log).run(
                cases.TestHandlerDomain(test))
        # A test assertion must reject the defect; a harness exception earns
        # no control credit. Save the actual diagnostic alongside its counts.
        if result.testsRun != 1 or not result.failures or result.errors:
            raise AssertionError((name, log.getvalue()))
        receipts.append({"control": name, "test": test,
                         "tests_run": result.testsRun,
                         "assertion_failures": len(result.failures),
                         "errors": len(result.errors), "diagnostics": log.getvalue()})
    print(json.dumps(receipts, indent=2))


if __name__ == "__main__":
    main()
