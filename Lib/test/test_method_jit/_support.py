"""Tests for the M8 direct-lowering SSA method JIT (default method JIT)."""

import gc
import subprocess
import sys
import textwrap
import unittest
from test.support import script_helper

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None

AVAILABLE = sys._jit.is_available() and _testinternalcapi is not None


def run_m8(code, *, jit="always", trace="off", extra_args=()):
    env = {"PYTHON_JIT": jit, "PYTHON_TRACE": trace, "__isolated": False}
    res = script_helper.assert_python_ok(*extra_args, "-c", textwrap.dedent(code), **env)
    return res.out.decode().strip()

