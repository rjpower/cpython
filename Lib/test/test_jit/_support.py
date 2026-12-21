"""The baseline JIT (Python/jit.c): code compiled under -X jit=always and
-X jit=on gives the interpreter's results and events.

Each case runs a script in a subprocess with the JIT off and with it on,
and compares what the two print."""

import os
import sys
import textwrap
import unittest
from test.support import import_helper, script_helper

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None

AVAILABLE = sys._jit.is_available()


def run(source, *xoptions, env=None):
    args = [arg for x in xoptions for arg in ("-X", x)]
    env = dict(env or {}, __isolated=False)
    result = script_helper.assert_python_ok(
        *args, "-c", textwrap.dedent(source), **env)
    return result.out.decode()


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class JitTestCase(unittest.TestCase):

    def check_same(self, source, modes=("always", "on")):
        """The script prints the same with the JIT off and in each mode."""
        expected = run(source, "jit=off")
        for mode in modes:
            with self.subTest(mode=mode):
                self.assertEqual(run(source, f"jit={mode}"), expected)
        return expected

    def check_compiled(self, source):
        """The script prints the same compiled; it reports what ran compiled
        as lines starting with 'active', which are True under always."""
        expected = run(source, "jit=off")
        got = run(source, "jit=always")
        active = [line for line in got.splitlines() if line.startswith("active")]
        self.assertTrue(active)
        for line in active:
            self.assertTrue(line.endswith("True"), got)
        strip = lambda out: [l for l in out.splitlines() if not l.startswith("active")]
        self.assertEqual(strip(got), strip(expected))
        return got


# The scripts of TestHandOff start with this: a function compiles at its
# first warm-up event until settle() raises the warm-up out of reach, so that
# the functions made after it (fresh() copies a code object) stay in the
# interpreter.
HAND_OFF_PRELUDE = """
import sys, types, _testinternalcapi as t
t.set_jit_warmup(1)
def settle():
    t.set_jit_warmup(1 << 30)
def fresh(f):
    return types.FunctionType(f.__code__.replace(), f.__globals__, f.__name__)
def compiled(f):
    return t.jit_unit(f.__code__) is not None
"""

TRANSFER_PRELUDE = """
import sys, weakref, _testinternalcapi as t
def stats():
    # Compiled code counts its switches only with Py_STATS: -1 without
    s = t.jit_stats()
    return s["handoffs"], s.get("switches", -1)
def report(name, before):
    # What the JIT did meanwhile: the evaluator's hand-offs into units and
    # compiled code's switches, for the record
    handoffs, switches = stats()
    switched = switches - before[1] if switches >= 0 else -1
    print(f"jit {name} handoffs={handoffs - before[0]} switches={switched}")
"""


def cfi_rows(program, initial, code_align=1):
    """Run a CFI program (code alignment code_align, data alignment -8) from
    the CIE's initial rule.  Returns [(location, rule)], one per location
    that the program advances to, from 0; a rule is (CFA register, CFA
    offset, {register: its offset from the CFA})."""
    reg, offset, saved = initial
    saved = dict(saved)
    stack = []
    rows = []
    location = 0
    i = 0

    def uleb():
        nonlocal i
        value = shift = 0
        while True:
            byte = program[i]
            i += 1
            value |= (byte & 0x7F) << shift
            shift += 7
            if not byte & 0x80:
                return value

    def flush():
        rows.append((location, (reg, offset, dict(saved))))

    while i < len(program):
        op = program[i]
        i += 1
        if op >> 6 == 1 or op in (0x02, 0x03, 0x04):    # advance_loc, loc1, loc2, loc4
            flush()
            if op >> 6 == 1:
                location += code_align * (op & 0x3F)
            else:
                width = {0x02: 1, 0x03: 2, 0x04: 4}[op]
                location += code_align * int.from_bytes(program[i:i + width], "little")
                i += width
        elif op >> 6 == 2:                              # offset
            saved[op & 0x3F] = -8 * uleb()
        elif op >> 6 == 3:                              # restore: no rule
            saved.pop(op & 0x3F, None)
        elif op == 0x00:                                # nop
            pass
        elif op == 0x0A:                                # remember_state
            stack.append((reg, offset, dict(saved)))
        elif op == 0x0B:                                # restore_state
            reg, offset, saved = stack.pop()
        elif op == 0x0C:                                # def_cfa
            reg, offset = uleb(), uleb()
        elif op == 0x0D:                                # def_cfa_register
            reg = uleb()
        elif op == 0x0E:                                # def_cfa_offset
            offset = uleb()
        else:
            raise AssertionError(f"unexpected CFA opcode {op:#x}")
    flush()
    return rows


def _has_gnu_backtrace():
    if _testinternalcapi is None or not hasattr(_testinternalcapi, "gnu_backtrace_unwind"):
        return False
    try:
        _testinternalcapi.gnu_backtrace_unwind()
        return True
    except RuntimeError:
        return False
