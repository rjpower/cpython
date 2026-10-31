"""Reproduce or verify all cases-generator products with a host Python."""

import argparse
import hashlib
import io
import json
from pathlib import Path
import sys


ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "Tools/cases_generator"))
import analyzer
import ir_generator
import ir_metadata_generator
import opcode_id_generator
import opcode_metadata_generator
import py_metadata_generator
import uop_id_generator


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--write", action="store_true")
    parser.add_argument("--receipt", type=Path)
    args = parser.parse_args()
    filenames = ["Python/bytecodes.c"]
    analysis = analyzer.analyze_files([str(ROOT / filenames[0])])
    domain = ir_generator.build_handler_domain(analysis)
    products = (
        ("Include/opcode_ids.h", opcode_id_generator.generate_opcode_header, ()),
        ("Include/internal/pycore_uop_ids.h", uop_id_generator.generate_uop_ids, (False,)),
        ("Include/internal/pycore_opcode_metadata.h", opcode_metadata_generator.generate_opcode_metadata, ()),
        ("Include/internal/pycore_ir_metadata.h", ir_metadata_generator.generate_ir_metadata, ()),
        ("Lib/_opcode_metadata.py", py_metadata_generator.generate_py_metadata, ()),
        ("Python/generated_ir_cases.c.h", ir_generator.generate_ir, (False,)),
        ("Python/ir_targets.h", ir_generator.generate_ir_targets, ()),
    )
    hashes = {}
    for filename, generate, extra in products:
        out = io.StringIO()
        generate(filenames, analysis, domain, out, *extra)
        data = out.getvalue().encode()
        path = ROOT / filename
        if args.write:
            path.write_bytes(data)
        if path.read_bytes() != data:
            raise AssertionError(f"stale generated product: {filename}")
        hashes[filename] = hashlib.sha256(data).hexdigest()
    receipt = {"handlers": domain.count,
               "operand_sources": dict(ir_generator.small_rhs_sources(analysis)),
               "products_sha256": hashes}
    if args.receipt:
        args.receipt.write_text(json.dumps(receipt, indent=2) + "\n")
    print(json.dumps(receipt, indent=2))


if __name__ == "__main__":
    main()
