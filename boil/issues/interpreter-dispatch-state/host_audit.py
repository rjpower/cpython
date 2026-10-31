"""Host-only generation, exact body preservation and entry-test negatives."""
import ast
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import re
import subprocess
import sys
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[3]
OUT = ROOT / 'build/dispatch-slot-base'
BASE = '5163eadffafeaa82fdb8d37e9ef65bfa239e6630'
sys.path.insert(0, str(ROOT / 'Tools/cases_generator'))
import analyzer
import ir_generator
import ir_metadata_generator
import opcode_id_generator
import opcode_metadata_generator
import py_metadata_generator
import uop_id_generator


def sha(data):
    return hashlib.sha256(data).hexdigest()


def base_bytes(name):
    return subprocess.check_output(['git', 'show', f'{BASE}:{name}'], cwd=ROOT)


def main():
    filenames = ['Python/bytecodes.c']
    analysis = analyzer.analyze_files(filenames)
    domain = ir_generator.build_handler_domain(analysis)
    products = {}
    for filename, generator, args in (
        ('Include/opcode_ids.h', opcode_id_generator.generate_opcode_header, ()),
        ('Include/internal/pycore_uop_ids.h', uop_id_generator.generate_uop_ids, (False,)),
        ('Include/internal/pycore_opcode_metadata.h', opcode_metadata_generator.generate_opcode_metadata, ()),
        ('Include/internal/pycore_ir_metadata.h', ir_metadata_generator.generate_ir_metadata, ()),
        ('Lib/_opcode_metadata.py', py_metadata_generator.generate_py_metadata, ()),
        ('Python/generated_ir_cases.c.h', ir_generator.generate_ir, (False,)),
        ('Python/ir_targets.h', ir_generator.generate_ir_targets, ()),
    ):
        output = io.StringIO()
        generator(filenames, analysis, domain, output, *args)
        generated = output.getvalue().encode()
        assert generated == (ROOT / filename).read_bytes(), filename
        if filename != 'Python/generated_ir_cases.c.h':
            assert generated == base_bytes(filename), filename
        products[filename] = sha(generated)

    source = (ROOT / 'Python/generated_ir_cases.c.h').read_text()
    binding = (r'(?m)^[ \t]*#if !_Py_TAIL_CALL_INTERP\n'
               r'[ \t]*PyValue \*slots = _PyFrame_Slots\(frame\);\n'
               r'[ \t]*\(void\)slots;\n[ \t]*#endif\n')
    stripped, aliases = re.subn(binding, '', source)
    assert aliases == 292
    assert stripped.encode() == base_bytes('Python/generated_ir_cases.c.h')
    reloads = re.findall(r'(?m)^.*\bslots = _PyFrame_Slots\(frame\);.*$', stripped)
    assert len(reloads) == 26
    predicted = re.findall(r'^\s*IR_PREDICTED\((\w+)\);', source, re.MULTILINE)
    labels = re.findall(r'^\s*LABEL\((\w+)\)$', source, re.MULTILINE)
    assert len(predicted) == 19 and len(labels) == 5

    old_ceval = base_bytes('Python/ceval.c').decode()
    expected = old_ceval.replace('    PyValue *slots;\n',
        '#if _Py_TAIL_CALL_INTERP\n    PyValue *slots;\n#endif\n', 1)
    expected = expected.replace('        slots = _PyFrame_Slots(frame);\n#if _Py_TAIL_CALL_INTERP\n',
        '#if _Py_TAIL_CALL_INTERP\n        slots = _PyFrame_Slots(frame);\n', 1)
    assert (ROOT / 'Python/ceval.c').read_text() == expected

    adapter_path = Path(__file__).with_name('host_tests.py')
    spec = importlib.util.spec_from_file_location('slot_base_host_tests', adapter_path)
    adapter = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(adapter)
    tests = adapter.load_module()
    original = ir_generator.declare_local_slots
    controls = []

    def absent(out):
        pass

    def tail_only(out):
        output = io.StringIO()
        original(ir_generator.CWriter(output, 0, False))
        out.emit(output.getvalue().replace('#if !_Py_TAIL_CALL_INTERP', '#if _Py_TAIL_CALL_INTERP'))

    for name, mutant in (('missing_entry_alias', absent), ('wrong_backend_guard', tail_only)):
        suite = unittest.TestSuite(tests.TestIRCases(case) for case in (
            'test_local_slots_initialized_after_entry_joins',
            'test_local_slots_initialized_at_common_labels'))
        stream = io.StringIO()
        with patch.object(ir_generator, 'declare_local_slots', mutant):
            result = unittest.TextTestRunner(stream=stream, verbosity=0).run(suite)
        assert not result.wasSuccessful() and result.failures and not result.errors
        log = OUT / (name + '.log')
        log.write_text(stream.getvalue())
        controls.append(dict(name=name, tests=result.testsRun, rejected_subtests=len(result.failures),
                             log=str(log), sha256=sha(log.read_bytes())))

    for name in ('Lib/test/test_generated_cases.py',
                 'Tools/cases_generator/ir_generator.py',
                 'boil/issues/interpreter-dispatch-state/host_tests.py',
                 'boil/issues/interpreter-dispatch-state/host_audit.py'):
        ast.parse((ROOT / name).read_text(), filename=name)
    result = dict(base=BASE, domain_count=domain.count, generated_handlers=287,
        predicted_joins=predicted, common_labels=labels, new_local_aliases=aliases,
        retained_reload_assignments=len(reloads), stripped_generated_bodies_byte_identical=True,
        tail_bootstrap_exact_expected_change=True, six_other_products_byte_identical=True,
        products_sha256=products, rejected_host_controls=controls,
        compiler_invocations=0, target_invocations=0, new_timing_samples=0)
    (OUT / 'host-audit.json').write_text(json.dumps(result, indent=2, sort_keys=True) + '\n')
    print(json.dumps(result, sort_keys=True))


if __name__ == '__main__':
    main()
