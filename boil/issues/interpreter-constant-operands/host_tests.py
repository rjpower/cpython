"""Run the unmodified generator test methods with a host-only test adapter.

The checkout's test.support uses 3.15 lazy-import syntax. The host is 3.14.
Only its stderr capture and tool import context are needed by this module;
provide those explicitly without importing the target Lib or interpreter.
No test assertions, generator inputs or test methods are rewritten.
"""

import contextlib
import importlib.util
import io
from pathlib import Path
import sys
import types
import unittest


ROOT = Path(__file__).resolve().parents[3]


@contextlib.contextmanager
def imports_under_tool(name):
    path = str(ROOT / "Tools" / name)
    sys.path.insert(0, path)
    try:
        yield
    finally:
        sys.path.remove(path)


def skip_if_missing(name):
    if not (ROOT / "Tools" / name).is_dir():
        raise unittest.SkipTest(f"missing tool {name}")


def load_module():
    package = types.ModuleType("test")
    package.__path__ = [str(ROOT / "Lib/test")]
    support = types.ModuleType("test.support")
    support.verbose = 0
    support.captured_stderr = lambda: contextlib.redirect_stderr(io.StringIO())
    test_tools = types.ModuleType("test.test_tools")
    test_tools.basepath = str(ROOT)
    test_tools.imports_under_tool = imports_under_tool
    test_tools.skip_if_missing = skip_if_missing
    package.support = support
    package.test_tools = test_tools
    sys.modules.update({"test": package, "test.support": support,
                        "test.test_tools": test_tools})
    spec = importlib.util.spec_from_file_location(
        "test.test_generated_cases", ROOT / "Lib/test/test_generated_cases.py")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def main():
    module = load_module()
    suite = unittest.defaultTestLoader.loadTestsFromModule(module)
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    return int(not result.wasSuccessful())


if __name__ == "__main__":
    raise SystemExit(main())
