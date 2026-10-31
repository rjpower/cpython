"""Audit source products and parse pending target tests without running them."""

import ast
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import re
import subprocess


ROOT = Path(__file__).resolve().parents[3]
BASE = "32f14069fd2a0b34b67f167621d2de4671369a49"


def original(path):
    return subprocess.run(["git", "show", f"{BASE}:{path}"], cwd=ROOT,
                          text=True, check=True, capture_output=True).stdout


def bodies(source):
    start = source.index("/* BEGIN INSTRUCTIONS */")
    end = source.index("/* END INSTRUCTIONS */")
    matches = list(re.finditer(r"TARGET\((\w+)\) \{", source[start:end]))
    return {match[1]: source[start + match.start():start + (
        matches[i + 1].start() if i + 1 < len(matches) else end - start)].strip()
        for i, match in enumerate(matches)}


def main():
    path = "Python/generated_ir_cases.c.h"
    before = bodies(original(path))
    after = bodies((ROOT / path).read_text())
    changed = [name for name in before if after.get(name) != before[name]]
    if changed:
        raise AssertionError(f"ordinary handler bodies changed: {changed}")
    added = sorted(set(after) - set(before))
    assert len(added) == 13, added
    old_formats = dict(re.findall(r"^\s*\[(\w+)\] = (\{ \.flags = .*),$",
                                  original("Include/internal/pycore_ir_metadata.h"), re.M))
    new_formats = dict(re.findall(r"^\s*\[(\w+)\] = (\{ \.flags = .*),$",
                       (ROOT / "Include/internal/pycore_ir_metadata.h").read_text(), re.M))
    assert old_formats and all(new_formats[name] == value
                               for name, value in old_formats.items())
    changed_paths = subprocess.run(["git", "diff", "--name-only", BASE], cwd=ROOT,
        text=True, check=True, capture_output=True).stdout.splitlines()
    parsed = []
    for filename in changed_paths:
        if filename.endswith(".py"):
            ast.parse((ROOT / filename).read_text(), filename=filename)
            parsed.append(filename)
    target = ROOT / "Lib/test/test_ir.py"
    tree = ast.parse(target.read_text())
    cls = next(node for node in tree.body if isinstance(node, ast.ClassDef)
               and node.name == "SmallRhsTest")
    ids = [f"test.test_ir.SmallRhsTest.{node.name}" for node in cls.body
           if isinstance(node, ast.FunctionDef) and node.name.startswith("test_")]
    receipt = {"reviewed_utc": datetime.now(timezone.utc).isoformat(),
        "source_base": BASE, "unchanged_ordinary_handlers": len(before),
        "unchanged_ordinary_formats": len(old_formats), "added_handlers": added,
        "host_ast_parsed": parsed, "pending_target_case_ids": ids,
        "target_module": str(target),
        "target_module_sha256": hashlib.sha256(target.read_bytes()).hexdigest(),
        "target_execution": False}
    print(json.dumps(receipt, indent=2))


if __name__ == "__main__":
    main()
